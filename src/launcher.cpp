#include "cache.h"
#include <utility>
#include "flyout.h"
#include "attachment.h"
#include "reminder.h"
#include "secure_file.h"
#include <xamlom.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <cstdio>
#include <set>

namespace fs = std::filesystem;
namespace {
struct CloseHandleDeleter { void operator()(HANDLE value) const { if (value) CloseHandle(value); } };
using Handle = std::unique_ptr<void, CloseHandleDeleter>;
struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};

bool ReadSettings(const fs::path& path, Settings& settings, std::vector<BYTE>* cacheContext = nullptr,
    std::vector<BYTE>* legacyContext = nullptr, std::vector<std::wstring>* additional = nullptr) {
    settings = Settings{};
    auto bytes = ReadDataFile(path, 32768);
    if (bytes.empty()) return false;
    DATA_BLOB encrypted{static_cast<DWORD>(bytes.size()), bytes.data()}, clear{};
    struct EraseData { DATA_BLOB& blob; ~EraseData() { if (blob.pbData) { SecureZeroMemory(blob.pbData, blob.cbData); LocalFree(blob.pbData); } } } eraseData{clear};
    if (!CryptUnprotectData(&encrypted, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear)) return false;
    const bool legacy = clear.cbData == LegacySettingsSize;
    const bool current = clear.cbData >= sizeof(Settings) && clear.cbData <= 18000 && !(clear.cbData % sizeof(wchar_t));
    if (legacy || current) memcpy(&settings, clear.pbData, legacy ? LegacySettingsSize : sizeof(Settings));
    std::vector<std::wstring> calendars;
    if (current && clear.cbData > sizeof(Settings)) {
        const auto* start = reinterpret_cast<const wchar_t*>(clear.pbData + sizeof(Settings));
        std::wstring_view remainder(start, (clear.cbData - sizeof(Settings)) / sizeof(wchar_t));
        if (settings.demo || remainder.back() == L'\n') return false;
        while (!remainder.empty()) {
            const auto split = remainder.find(L'\n');
            const auto url = remainder.substr(0, split);
            if (url.empty() || url.size() >= std::size(settings.url) || calendars.size() == 3 ||
                std::any_of(url.begin(), url.end(), [](wchar_t value) { return value <= L' ' || value == L'\\'; })) return false;
            calendars.emplace_back(url);
            remainder.remove_prefix(split == remainder.npos ? remainder.size() : split + 1);
        }
    }
    const auto paddedString = [](const auto& value) {
        const auto end = std::find(std::begin(value), std::end(value), L'\0');
        return end != std::end(value) && std::all_of(end, std::end(value), [](wchar_t c) { return c == L'\0'; });
    };
    const bool valid = (legacy || current) && paddedString(settings.url) && paddedString(settings.username) &&
        paddedString(settings.password) && settings.demo <= 1 && !(settings.flags & ~KnownSettingsFlags) && settings.reminderMinutes <= 1440;
    if (valid && cacheContext) {
        auto identity = std::wstring(settings.url) + L'\0' + settings.username + L'\0' + (settings.demo ? L"1" : L"0");
        for (size_t i = 0; i < calendars.size(); ++i) identity += (i == 0 ? L'\0' : L'\n') + calendars[i];
        const auto key = ReminderId(identity, 0);
        if (key.empty()) return false;
        const auto* first = reinterpret_cast<const BYTE*>(key.data());
        cacheContext->assign(first, first + key.size() * sizeof(wchar_t));
    }
    if (valid && legacyContext) *legacyContext = std::move(bytes);
    if (valid && additional) *additional = std::move(calendars);
    return valid;
}

bool IsNotificationWindow(HWND window) {
    if (!window) return false;
    wchar_t name[64];
    if (!GetClassNameW(window, name, ARRAYSIZE(name)) || wcscmp(name, L"Windows.UI.Core.CoreWindow")) return false;
    DWORD pid{};
    GetWindowThreadProcessId(window, &pid);
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    wchar_t executable[MAX_PATH];
    DWORD size = ARRAYSIZE(executable);
    wchar_t windows[MAX_PATH];
    if (!process || !QueryFullProcessImageNameW(process.get(), 0, executable, &size) ||
        !GetWindowsDirectoryW(windows, ARRAYSIZE(windows))) return false;
    const auto expected = fs::path(windows) / L"SystemApps" / L"ShellExperienceHost_cw5n1h2txyewy" / L"ShellExperienceHost.exe";
    return _wcsicmp(executable, expected.c_str()) == 0;
}

BOOL CALLBACK ProbeMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM value) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    const auto area = info.rcWork;
    const auto window = WindowFromPoint({area.right - 50, area.bottom - 96});
    if (!IsNotificationWindow(window)) return TRUE;
    *reinterpret_cast<HWND*>(value) = window;
    return FALSE;
}

constexpr ULONGLONG RefreshIntervalMs = 60000;
constexpr int ExtraDaysBefore = 62, ExtraDaysAfter = 62;

class CalendarSync {
public:
    CalendarSync(const Settings& settings, const std::vector<std::wstring>& additional, fs::path cacheFile, DATA_BLOB entropy, std::wofstream& status, DATA_BLOB legacyEntropy = {})
        : settings(settings), additional(additional), cacheFile(std::move(cacheFile)), entropy(entropy), status(status),
          home(LoadCalendarCache(this->cacheFile, entropy)) {
        if (!home.first && legacyEntropy.cbData) {
            home = LoadCalendarCache(this->cacheFile, legacyEntropy);
            if (home.first && !SaveCalendarCache(this->cacheFile, entropy, home))
                status << L"Could not migrate the calendar cache.\n";
        }
        if (home.first) status << L"Loaded the saved cache for " << home.days.size() << L" event dates.\n";
    }
    const std::vector<TimedEvent>& TimedEvents() const { return home.timed; }

    void Tick(FlyoutState& state, HANDLE mutex, bool isOpen) {
        SYSTEMTIME local{};
        GetLocalTime(&local);
        const LONG key = DayKey(local);
        const auto now = GetTickCount64();
        const bool opened = isOpen && !wasOpen;
        wasOpen = isOpen;
        if (key != today) {
            today = key;
            const auto date = DayFromKey(today);
            homeRange = {AddDays(date, -CacheDaysBeforeToday), AddDays(date, CacheDaysAfterToday + 1)};
            refreshHome = dirty = true;
        }
        const bool requested = InterlockedExchange(&state.refreshRequested, 0) != 0;
        if (requested) manualDay = ReadShared(state.requestedDay);
        if (opened || requested || now >= nextRefresh) {
            refreshHome = true;
            refreshExtra = isOpen;
            failedExtra = {};
            nextRefresh = now + RefreshIntervalMs;
        }

        FinishRequest();
        if (!pending.valid()) {
            if (refreshHome) {
                refreshHome = false;
                nextRefresh = now + RefreshIntervalMs;
                StartRequest(homeRange, true);
            } else if (isOpen) {
                const LONG visible = ReadShared(state.visibleDay);
                const LONG selected = ReadShared(state.requestedDay);
                const auto outsideHome = [this](LONG day) {
                    return day && (day < DayKey(homeRange.first) || day >= DayKey(homeRange.end));
                };
                const LONG requestedDay = std::exchange(manualDay, 0L);
                const LONG distant = outsideHome(requestedDay) ? requestedDay :
                    (outsideHome(visible) ? visible : (outsideHome(selected) ? selected : 0));
                if (distant && !failedExtra.Contains(distant) && (refreshExtra || !extra.Contains(distant))) {
                    refreshExtra = false;
                    const auto date = DayFromKey(distant);
                    StartRequest({AddDays(date, -ExtraDaysBefore), AddDays(date, ExtraDaysAfter + 1)}, false);
                }
            }
        }
        if (dirty) Publish(state, mutex);
    }

private:
    void StartRequest(CalendarRange range, bool forHome) {
        requestIsHome = forHome;
        requestedRange = range;
        pending = std::async(std::launch::async, [settings = &settings, additional = &additional, range] {
            const ComApartment apartment;
            if (FAILED(apartment.result)) return CalendarSnapshot{{}, L"Could not initialize calendar sync."};
            return QueryCalendars(*settings, *additional, range);
        });
    }

    void FinishRequest() {
        if (!pending.valid() || pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        auto result = pending.get();
        auto& error = requestIsHome ? homeError : extraError;
        if (error != result.error) {
            dirty = true;
            error = std::move(result.error);
            if (!error.empty()) status << error << L'\n';
        }
        CachedCalendar resolved{DayKey(requestedRange.first), DayKey(requestedRange.end), std::move(result.days), std::move(result.timed)};
        if (!error.empty() && !result.synchronizedCalendars) {
            if (!requestIsHome) failedExtra = std::move(resolved);
            return;
        }
        auto& target = requestIsHome ? home : extra;
        if (result.failedCalendars) {
            const auto failed = [&](unsigned number) { return number && (result.failedCalendars & (1u << (number - 1))); };
            for (const auto& [day, entries] : target.days) {
                if (!resolved.Contains(day)) continue;
                for (const auto& entry : entries)
                    if (failed(CalendarNumber(entry))) resolved.days[day].push_back(entry);
            }
            for (const auto& event : target.timed)
                if (failed(event.calendarNumber)) resolved.timed.push_back(event);
            if (target.first == resolved.first && target.end == resolved.end) resolved.lastSuccess = target.lastSuccess;
        } else {
            FILETIME completed{};
            GetSystemTimeAsFileTime(&completed);
            resolved.lastSuccess = (static_cast<uint64_t>(completed.dwHighDateTime) << 32) | completed.dwLowDateTime;
        }
        const bool changed = target.first != resolved.first || target.end != resolved.end ||
            target.days != resolved.days || target.timed != resolved.timed;
        target = std::move(resolved);
        dirty = true;
        if (requestIsHome) {
            const auto now = GetTickCount64();
            if (changed || now >= nextCacheCheckpoint) {
                const bool saved = SaveCalendarCache(cacheFile, entropy, home);
                if (!saved) status << L"Could not save the calendar cache.\n";
                nextCacheCheckpoint = now + (saved ? 30 * RefreshIntervalMs : RefreshIntervalMs);
            }
            status << L"Checked CalDAV. Cached " << home.days.size() << L" event dates.\n";
        }
    }

    void Publish(FlyoutState& state, HANDLE mutex) {
        const auto snapshot = PrepareAgenda(homeRange, home, extra, homeError, extraError);
        // The shell must never hold up synchronization or reminder delivery.
        // Leave dirty set on contention and retry publication on the next tick.
        const AgendaLock lock(mutex, 0);
        if (!lock.OwnsMutex()) return;
        state.agenda.index = snapshot.index;
        std::copy(snapshot.text.begin(), snapshot.text.end(), state.agenda.text);
        InterlockedIncrement(&state.agendaRevision);
        dirty = false;
    }

    const Settings& settings;
    const std::vector<std::wstring>& additional;
    const fs::path cacheFile;
    const DATA_BLOB entropy;
    std::wofstream& status;
    CachedCalendar home, extra, failedExtra;
    std::wstring homeError, extraError;
    CalendarRange homeRange{}, requestedRange{};
    std::future<CalendarSnapshot> pending;
    LONG today{}, manualDay{};
    ULONGLONG nextRefresh{}, nextCacheCheckpoint{};
    bool wasOpen{}, refreshHome{}, refreshExtra{}, requestIsHome{}, dirty{true};
};

constexpr wchar_t BuildStatus[] = L"wincal 0.6.0.";
constexpr wchar_t FlyoutModule[] = L"CalendarFlyout-060.dll";

class Reminders {
public:
    Reminders(const Settings& config, const fs::path& root) : settings(config), path(root / L"reminder-state.bin"),
        connection(ReminderId(std::wstring(config.url) + L'\0' + config.username, 0)), history(LoadReminderHistory(path, connection)) {}

    void Tick(const std::vector<TimedEvent>& events, std::wofstream& status) {
        const auto tick = GetTickCount64();
        if (tick < nextAttempt) return;
        nextAttempt = tick + 1000;
        FILETIME file{};
        GetSystemTimeAsFileTime(&file);
        ULARGE_INTEGER now{};
        now.LowPart = file.dwLowDateTime; now.HighPart = file.dwHighDateTime;
        if (events != previousEvents) {
            std::set<std::wstring> current;
            for (const auto& event : events) current.insert(event.id);
            for (const auto& event : previousEvents)
                if (!current.contains(event.id) && history.contains(event.id)) RemoveReminderNotification(event.id);
            previousEvents = events;
        }
        for (const auto& event : DueReminders(events, settings, now.QuadPart, history)) {
            std::wstring error;
            const auto saved = [&](const auto& values) {
                const bool success = !connection.empty() && SaveReminderHistory(path, values, connection);
                if (!success) error = L"Reminders paused: the encrypted reminder history could not be saved.";
                return success;
            };
            if (!DeliverReminder(event, now.QuadPart, history, saved, [&] { return ShowReminder(event, settings, error); })) {
                if (error != lastError) { status << error << L'\n'; lastError = error; }
                nextAttempt = tick + 60000;
                break;
            }
            lastError.clear();
            status << L"Displayed a calendar reminder.\n";
        }
    }
private:
    const Settings& settings;
    fs::path path;
    std::wstring connection, lastError;
    ReminderHistory history;
    std::vector<TimedEvent> previousEvents;
    ULONGLONG nextAttempt{};
};

class FlyoutAttachment {
public:
    FlyoutAttachment(decltype(&InitializeXamlDiagnosticsEx) initialize, fs::path dll)
        : initialize(initialize), dll(std::move(dll)) {}

    void Tick(HWND window, FlyoutState& state, HANDLE mapping, HANDLE agendaMutex, std::wofstream& status) {
        const auto now = GetTickCount64();
        attempt.Poll(now);
        if (window) {
            DWORD pid{};
            GetWindowThreadProcessId(window, &pid);
            if (pid != previousPid) {
                attempt.Reset();
                InterlockedExchange64(&state.attachmentOffer, 0);
                InterlockedExchange(&state.loadedPid, 0);
                previousPid = pid;
                endpoint = 1;
                nextAttempt = 0;
                lastStage = lastError = 0;
                InterlockedExchange(&state.error, 0);
                InterlockedExchange(&state.stage, 1);
            }
            if (pid && ReadShared64(state.attachmentOffer) >= 0 && !attempt.Pending() && now >= nextAttempt) {
                const auto result = attempt.Begin(initialize, pid, state, mapping, agendaMutex, dll.c_str(), endpoint, ++token, now);
                if (result != HRESULT_FROM_WIN32(ERROR_NOT_FOUND) && result != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND))
                    status << L"Endpoint " << endpoint << L": 0x" << std::hex << static_cast<unsigned long>(result) << std::dec << L'\n';
                endpoint = endpoint == 32 ? 1 : endpoint + 1;
                nextAttempt = now + (SUCCEEDED(result) || endpoint == 1 ? 2000 : 150);
            }
        }
        const wchar_t* stages[] = {L"", L"Stock calendar window detected.", L"Module loaded in the calendar process.",
            L"Reached the calendar window thread.", L"Found the stock CalendarControl.", L"Inserted Events into the stock calendar."};
        const LONG stage = ReadShared(state.stage);
        for (LONG index = lastStage + 1; index <= stage && index < ARRAYSIZE(stages); ++index)
            status << stages[index] << L'\n';
        lastStage = stage;
        const LONG error = ReadShared(state.error);
        if (error && error != lastError) {
            status << L"Flyout inspection error 0x" << std::hex << static_cast<unsigned long>(error) << std::dec << L'\n';
            lastError = error;
        }
    }

private:
    decltype(&InitializeXamlDiagnosticsEx) initialize;
    const fs::path dll;
    DWORD previousPid{};
    unsigned endpoint = 1;
    ULONGLONG nextAttempt{};
    LONG lastStage{}, lastError{};
    LONG64 token{};
    AttachmentAttempt attempt;
};

int Watch(const fs::path& root) {
    Handle instance(CreateMutexW(nullptr, TRUE, L"Local\\Win11CalendarFix.InFlyout"));
    if (!instance) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    const auto log = root / L"status.txt";
    if (!SafeDataPath(log)) return 1;
    std::wofstream status(log, std::ios::trunc);
    status << BuildStatus << L" Waiting for the stock calendar.\n" << std::flush;

    const auto settingsFile = root / L"settings.bin";
    Settings settings;
    std::vector<BYTE> cacheContext, legacyContext;
    std::vector<std::wstring> additional;
    struct Erase { Settings& settings; ~Erase() { SecureZeroMemory(&settings, sizeof(settings)); } } erase{settings};
    if (!ReadSettings(settingsFile, settings, &cacheContext, &legacyContext, &additional)) {
        status << L"Could not read saved settings.\n";
        return 1;
    }
    const DATA_BLOB entropy{static_cast<DWORD>(cacheContext.size()), cacheContext.data()};
    const DATA_BLOB legacyEntropy{static_cast<DWORD>(legacyContext.size()), legacyContext.data()};
    CalendarSync sync(settings, additional, root / L"events.bin", entropy, status, legacyEntropy);
    const ComApartment apartment;
    if (FAILED(apartment.result)) return 1;
    SetCurrentProcessExplicitAppUserModelID(ReminderAppId);
    Reminders reminders(settings, root);
    if (!(settings.flags & RemindersEnabled) || !(settings.flags & ReminderTitles)) ClearReminderNotifications();

    Handle agendaMutex(CreateMutexW(nullptr, FALSE, nullptr));
    Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FlyoutState), nullptr));
    if (!agendaMutex || !mapping) return 1;
    auto view = static_cast<FlyoutState*>(MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(FlyoutState)));
    if (!view) return 1;
    struct Unmap { FlyoutState* view; ~Unmap() { UnmapViewOfFile(view); } } unmap{view};
    GUID nonce{};
    if (FAILED(CoCreateGuid(&nonce))) return 1;
    view->protocol = FlyoutProtocol;
    static_assert(sizeof(nonce) == sizeof(view->nonce));
    memcpy(view->nonce, &nonce, sizeof(nonce));
    const auto xaml = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!xaml) {
        status << L"Windows XAML runtime is unavailable.\n";
        return 1;
    }
    const auto initialize = reinterpret_cast<decltype(&InitializeXamlDiagnosticsEx)>(GetProcAddress(xaml, "InitializeXamlDiagnosticsEx"));
    if (!initialize) return 1;

    FlyoutAttachment attachment(initialize, root / FlyoutModule);
    LONG lastSelection{};
    while (fs::exists(settingsFile)) {
        HWND window{};
        EnumDisplayMonitors(nullptr, nullptr, ProbeMonitor, reinterpret_cast<LPARAM>(&window));
        InterlockedExchange64(&view->window, reinterpret_cast<LONG64>(window));
        sync.Tick(*view, agendaMutex.get(), window != nullptr);
        reminders.Tick(sync.TimedEvents(), status);
        attachment.Tick(window, *view, mapping.get(), agendaMutex.get(), status);
        const LONG selection = ReadShared(view->cachedSelection);
        if (selection != lastSelection) {
            status << L"Displayed " << selection << L" directly from the cached agenda.\n";
            lastSelection = selection;
        }
        if (status.tellp() >= 64 * 1024) {
            status.close();
            if (!SafeDataPath(log)) return 1;
            status.open(log, std::ios::trunc);
            status << BuildStatus << L" Recent calendar activity.\n";
        }
        status.flush();
        Sleep(200);
    }
    return 0;
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
        int count{};
        auto args = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!args) return 1;
        const fs::path root = fs::path(args[0]).parent_path();
        if (count >= 2 && (!wcscmp(args[1], L"--toast-server") || !wcscmp(args[1], L"--register-notifications") || !wcscmp(args[1], L"--unregister-notifications"))) {
            const bool server = !wcscmp(args[1], L"--toast-server");
            const bool remove = !wcscmp(args[1], L"--unregister-notifications");
            LocalFree(args);
            const ComApartment apartment;
            if (FAILED(apartment.result)) return 1;
            return server ? RunReminderActivationServer() : ConfigureReminderRegistration(remove);
        }
        const bool reminderTest = count == 2 && !wcscmp(args[1], L"--test-reminder");
        const bool discovery = count == 3 && wcscmp(args[1], L"--discover") == 0;
        const bool quiet = count == 3 && wcscmp(args[1], L"--check") == 0;
        const bool test = quiet || (count == 3 && wcscmp(args[1], L"--test") == 0);
        const fs::path settingsFile = (test || discovery) ? fs::path(args[2]) : root / L"settings.bin";
        LocalFree(args);
        if (reminderTest) {
            const ComApartment apartment;
            Settings settings;
            if (FAILED(apartment.result) || !ReadSettings(settingsFile, settings)) return 1;
            FILETIME file{};
            GetSystemTimeAsFileTime(&file);
            ULARGE_INTEGER now{};
            now.LowPart = file.dwLowDateTime; now.HighPart = file.dwHighDateTime;
            TimedEvent event{ReminderId(L"wincal reminder test", now.QuadPart), L"wincal reminder test", now.QuadPart + 300 * TicksPerSecond};
            settings.flags |= ReminderTitles;
            std::wstring error;
            const bool shown = ShowReminder(event, settings, error);
            SecureZeroMemory(&settings, sizeof(settings));
            if (!shown) MessageBoxW(nullptr, error.c_str(), L"wincal reminder", MB_OK | MB_ICONINFORMATION);
            return shown ? 0 : 1;
        }
        if (discovery) {
            const ComApartment apartment;
            Settings settings;
            if (FAILED(apartment.result) || !ReadSettings(settingsFile, settings)) return 1;
            const auto result = DiscoverCalendars(settings);
            SecureZeroMemory(&settings, sizeof(settings));
            if (!result.error.empty()) { fwprintf(stderr, L"%ls\n", result.error.c_str()); return 1; }
            for (const auto& calendar : result.calendars) {
                const auto row = calendar.url + L"\t" + calendar.name + L"\n";
                const int length = WideCharToMultiByte(CP_UTF8, 0, row.data(), static_cast<int>(row.size()), nullptr, 0, nullptr, nullptr);
                if (length <= 0) return 1;
                std::string utf8(length, '\0');
                if (!WideCharToMultiByte(CP_UTF8, 0, row.data(), static_cast<int>(row.size()), utf8.data(), length, nullptr, nullptr) ||
                    fwrite(utf8.data(), 1, utf8.size(), stdout) != utf8.size()) return 1;
            }
            return 0;
        }
        if (!test) return Watch(root);

        Settings settings;
        Agenda agenda;
        std::vector<std::wstring> additional;
        if (ReadSettings(settingsFile, settings, nullptr, nullptr, &additional)) {
            SYSTEMTIME today{};
            GetLocalTime(&today);
            if (additional.empty()) agenda = QueryAgenda(settings, today);
            else {
                const auto day = DayFromKey(DayKey(today));
                auto snapshot = QueryCalendars(settings, additional, {day, AddDays(day, 1)});
                agenda = {std::move(snapshot.days[DayKey(day)]), std::move(snapshot.error)};
            }
        } else agenda.error = L"Couldn't read the connection settings.";
        SecureZeroMemory(&settings, sizeof(settings));
        const auto success = L"Calendar connected. Events today: " + std::to_wstring(agenda.events.size());
        if (quiet && !agenda.error.empty()) fwprintf(stderr, L"%ls\n", agenda.error.c_str());
        if (!quiet) MessageBoxW(nullptr, agenda.error.empty() ? success.c_str() : agenda.error.c_str(), L"CalDAV connection", MB_OK);
        return agenda.error.empty() ? 0 : 1;
    } catch (...) { return 1; }
}
