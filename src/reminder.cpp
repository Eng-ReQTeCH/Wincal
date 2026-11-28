#include "reminder.h"
#include "secure_file.h"
#include <bcrypt.h>
#include <wincrypt.h>
#include <unknwn.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <propkey.h>
#include <propvarutil.h>
#include <notificationactivationcallback.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.UI.Notifications.h>
#include <algorithm>
#include <sstream>
#include <memory>
#include <set>

namespace {
std::wstring EscapeText(std::wstring_view value) {
    std::wstring result;
    for (size_t i = 0; i < value.size() && i < 180; ++i) {
        const auto character = value[i];
        if (character >= 0xd800 && character <= 0xdbff) {
            if (i + 1 < value.size() && i + 1 < 180 && value[i + 1] >= 0xdc00 && value[i + 1] <= 0xdfff) {
                result += character; result += value[++i];
            }
            continue;
        }
        if (character < L' ' || (character >= 0xdc00 && character <= 0xdfff) || character >= 0xfffe) continue;
        switch (character) {
        case L'&': result += L"&amp;"; break;
        case L'<': result += L"&lt;"; break;
        case L'>': result += L"&gt;"; break;
        case L'"': result += L"&quot;"; break;
        case L'\'': result += L"&apos;"; break;
        default: result += character;
        }
    }
    return result;
}
bool ValidId(std::wstring_view value) {
    return value.size() == 64 && value.find_first_not_of(L"0123456789abcdef") == value.npos;
}
struct Data {
    DATA_BLOB value{};
    ~Data() { if (value.pbData) { SecureZeroMemory(value.pbData, value.cbData); LocalFree(value.pbData); } }
};
}

std::wstring ReminderId(std::wstring_view identity, uint64_t startUtc) {
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
    const auto input = std::wstring(identity) + L'\0' + std::to_wstring(startUtc);
    BYTE digest[32]{};
    const auto status = BCryptHash(algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(input.data())),
        static_cast<ULONG>(input.size() * sizeof(wchar_t)), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) return {};
    constexpr wchar_t hex[] = L"0123456789abcdef";
    std::wstring id;
    for (const auto byte : digest) { id += hex[byte >> 4]; id += hex[byte & 15]; }
    return id;
}

std::wstring ReminderXml(const TimedEvent& event, const Settings& settings) {
    ULARGE_INTEGER ticks{};
    ticks.QuadPart = event.startUtc;
    const FILETIME file{ticks.LowPart, ticks.HighPart};
    SYSTEMTIME utc{}, local{};
    wchar_t time[32]{};
    if (FileTimeToSystemTime(&file, &utc) && SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &local))
        swprintf_s(time, L"Starts at %02u:%02u", local.wHour, local.wMinute);
    const auto title = (settings.flags & ReminderTitles) && !event.title.empty() ? EscapeText(event.title) : L"Calendar reminder";
    // No calendar-provided URLs, images, commands, or activation arguments.
    return L"<toast scenario=\"reminder\" duration=\"long\"><visual><binding template=\"ToastGeneric\"><text>" +
        title + L"</text><text>" + time + L"</text></binding></visual>" +
        ((settings.flags & ReminderSound) ? L"<audio src=\"ms-winsoundevent:Notification.Reminder\"/>" : L"<audio silent=\"true\"/>") +
        L"<actions><action activationType=\"system\" arguments=\"dismiss\" content=\"Dismiss\"/></actions></toast>";
}

bool ShowReminder(const TimedEvent& event, const Settings& settings, std::wstring& error, std::wstring_view appId) {
    const wchar_t* stage = L"identity";
    try {
        using namespace winrt::Windows;
        winrt::check_hresult(SetCurrentProcessExplicitAppUserModelID(std::wstring(appId).c_str()));
        stage = L"notifier";
        const auto notifier = UI::Notifications::ToastNotificationManager::CreateToastNotifier(winrt::hstring{appId});
        stage = L"notification settings";
        try {
            if (notifier.Setting() != UI::Notifications::NotificationSetting::Enabled) {
                error = L"Windows notifications are disabled for wincal. Check Windows notification settings.";
                return false;
            }
        } catch (const winrt::hresult_error& value) {
            // A new unpackaged identity may have no settings record until its
            // first toast. Let Show honor Windows policy; never create/enable a
            // notification-permission registry value ourselves.
            if (value.code() != HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) throw;
        }
        winrt::Windows::Data::Xml::Dom::XmlDocument document;
        stage = L"content";
        document.LoadXml(ReminderXml(event, settings));
        UI::Notifications::ToastNotification notification{document};
        // Expire shortly after the event starts, so Notification Center does not
        // keep an old alarm indefinitely. Windows retains control over DND/sound.
        notification.ExpirationTime(Foundation::DateTime{Foundation::TimeSpan{static_cast<int64_t>(event.startUtc + 600 * TicksPerSecond)}});
        notification.Tag(event.id.substr(0, 16));
        notification.Group(L"calendar");
        stage = L"delivery";
        notifier.Show(notification);
        error.clear();
        return true;
    } catch (const winrt::hresult_error& value) {
        wchar_t code[16]{};
        swprintf_s(code, L"0x%08X", static_cast<unsigned>(value.code()));
        error = L"Windows could not show the calendar reminder (" + std::wstring(stage) + L", " + code + L"). Check notification registration and Windows notification settings.";
        return false;
    } catch (...) { error = L"Windows could not show the calendar reminder."; return false; }
}

void ClearReminderNotifications() {
    try { winrt::Windows::UI::Notifications::ToastNotificationManager::History().Clear(ReminderAppId); } catch (...) {}
}
void RemoveReminderNotification(std::wstring_view id) {
    try { winrt::Windows::UI::Notifications::ToastNotificationManager::History().Remove(winrt::hstring{id.substr(0, 16)}, L"calendar", ReminderAppId); } catch (...) {}
}

bool RegisterReminderShortcut(const std::filesystem::path& executable, const std::filesystem::path& shortcut, std::wstring_view appId) {
    if (!SafeDataPath(executable) || !SafeDataPath(shortcut)) return false;
    try {
        // Do not overwrite a shortcut belonging to a different executable.
        if (std::filesystem::exists(shortcut) && !RemoveReminderShortcut(executable, shortcut)) return false;
        const auto link = winrt::create_instance<IShellLinkW>(CLSID_ShellLink);
        winrt::check_hresult(link->SetPath(executable.c_str()));
        winrt::check_hresult(link->SetArguments(L"--background"));
        winrt::check_hresult(link->SetDescription(L"wincal calendar and reminders"));
        const auto properties = link.as<IPropertyStore>();
        PROPVARIANT value{};
        winrt::check_hresult(InitPropVariantFromString(std::wstring(appId).c_str(), &value));
        auto result = properties->SetValue(PKEY_AppUserModel_ID, value);
        PropVariantClear(&value);
        winrt::check_hresult(result);
        winrt::check_hresult(InitPropVariantFromCLSID(ReminderActivatorId, &value));
        result = properties->SetValue(PKEY_AppUserModel_ToastActivatorCLSID, value);
        PropVariantClear(&value);
        winrt::check_hresult(result);
        winrt::check_hresult(properties->Commit());
        GUID nonce{};
        winrt::check_hresult(CoCreateGuid(&nonce));
        wchar_t name[40]{};
        StringFromGUID2(nonce, name, _countof(name));
        auto staging = shortcut.parent_path() / (std::wstring(name) + L".lnk");
        const auto saved = link.as<IPersistFile>()->Save(staging.c_str(), TRUE);
        const bool moved = SUCCEEDED(saved) && SafeDataPath(shortcut) && MoveFileExW(staging.c_str(), shortcut.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!moved) DeleteFileW(staging.c_str());
        else SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, shortcut.c_str(), nullptr);
        return moved;
    } catch (...) { return false; }
}

bool RemoveReminderShortcut(const std::filesystem::path& executable, const std::filesystem::path& shortcut) {
    if (!SafeDataPath(shortcut)) return false;
    if (!std::filesystem::exists(shortcut)) return true;
    try {
        const auto link = winrt::create_instance<IShellLinkW>(CLSID_ShellLink);
        winrt::check_hresult(link.as<IPersistFile>()->Load(shortcut.c_str(), STGM_READ));
        wchar_t target[32768]{};
        winrt::check_hresult(link->GetPath(target, _countof(target), nullptr, SLGP_RAWPATH));
        if (_wcsicmp(target, executable.c_str())) return false;
        const bool removed = DeleteFileW(shortcut.c_str()) != FALSE;
        if (removed) SHChangeNotify(SHCNE_DELETE, SHCNF_PATHW, shortcut.c_str(), nullptr);
        return removed;
    } catch (...) { return false; }
}

int ConfigureReminderRegistration(bool remove) {
    PWSTR programs{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs))) return 1;
    const auto shortcut = std::filesystem::path(programs) / L"wincal.lnk";
    CoTaskMemFree(programs);
    wchar_t executable[32768]{};
    const auto length = GetModuleFileNameW(nullptr, executable, _countof(executable));
    if (!length || length >= _countof(executable)) return 1;
    if (remove) { ClearReminderNotifications(); return RemoveReminderShortcut(executable, shortcut) ? 0 : 1; }
    return RegisterReminderShortcut(executable, shortcut) ? 0 : 1;
}

namespace {
struct ActivationSignal { HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~ActivationSignal() { if (event) CloseHandle(event); } };
struct ReminderActivator : winrt::implements<ReminderActivator, INotificationActivationCallback> {
    std::shared_ptr<ActivationSignal> signal;
    bool serverLock{};
    ~ReminderActivator() { if (serverLock && CoReleaseServerProcess() == 0) SetEvent(signal->event); }
    HRESULT STDMETHODCALLTYPE Activate(LPCWSTR, LPCWSTR, const NOTIFICATION_USER_INPUT_DATA*, ULONG) noexcept override {
        // Notification content never selects a command, URL, file, or argument.
        return S_OK;
    }
};
struct ReminderFactory : winrt::implements<ReminderFactory, IClassFactory> {
    std::shared_ptr<ActivationSignal> signal;
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        try {
            const auto instance = winrt::make_self<ReminderActivator>();
            instance->signal = signal;
            CoAddRefServerProcess();
            instance->serverLock = true;
            return instance->QueryInterface(iid, result);
        }
        catch (...) { return winrt::to_hresult(); }
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) noexcept override {
        if (lock) CoAddRefServerProcess();
        else if (CoReleaseServerProcess() == 0) SetEvent(signal->event);
        return S_OK;
    }
};
}

int RunReminderActivationServer() {
    try {
        const auto signal = std::make_shared<ActivationSignal>();
        if (!signal->event) return 1;
        const auto factory = winrt::make_self<ReminderFactory>();
        factory->signal = signal;
        DWORD cookie{};
        winrt::check_hresult(CoRegisterClassObject(ReminderActivatorId, factory.get(), CLSCTX_LOCAL_SERVER, REGCLS_MULTIPLEUSE, &cookie));
        while (WaitForSingleObject(signal->event, 15000) == WAIT_TIMEOUT) {
            const auto references = CoAddRefServerProcess();
            CoReleaseServerProcess();
            if (references == 1) break;
        }
        CoRevokeClassObject(cookie);
        return 0;
    } catch (...) { return 1; }
}

std::vector<TimedEvent> DueReminders(const std::vector<TimedEvent>& events, const Settings& settings,
    uint64_t nowUtc, const ReminderHistory& history) {
    if (!(settings.flags & RemindersEnabled) || settings.reminderMinutes > 1440) return {};
    size_t recent = 0;
    for (const auto& [id, delivered] : history)
        if (delivered > nowUtc || nowUtc - delivered < 60 * TicksPerSecond) ++recent;
    if (recent >= 3) return {};
    std::vector<TimedEvent> due;
    std::set<std::wstring> seen;
    for (const auto& event : events) {
        const auto lead = static_cast<uint64_t>(settings.reminderMinutes) * 60 * TicksPerSecond;
        if (!ValidId(event.id) || history.contains(event.id) || event.startUtc < lead ||
            nowUtc < event.startUtc - lead || (nowUtc > event.startUtc && nowUtc - event.startUtc > 30 * TicksPerSecond)) continue;
        if (seen.insert(event.id).second) due.push_back(event);
    }
    std::sort(due.begin(), due.end(), [](const auto& a, const auto& b) { return a.startUtc < b.startUtc || (a.startUtc == b.startUtc && a.id < b.id); });
    if (due.size() > 3 - recent) due.resize(3 - recent);
    return due;
}

ReminderHistory LoadReminderHistory(const std::filesystem::path& path, std::wstring_view connection) {
    auto bytes = ReadDataFile(path, 128 * 1024);
    if (bytes.empty()) return {};
    DATA_BLOB encrypted{static_cast<DWORD>(bytes.size()), bytes.data()};
    DATA_BLOB entropy{static_cast<DWORD>(connection.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(connection.data()))};
    Data clear;
    if (!CryptUnprotectData(&encrypted, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear.value) || clear.value.cbData % sizeof(wchar_t)) return {};
    std::wistringstream records(std::wstring(reinterpret_cast<wchar_t*>(clear.value.pbData), clear.value.cbData / sizeof(wchar_t)));
    std::wstring header, line;
    if (!std::getline(records, header) || header != L"wincal-reminders-1") return {};
    ReminderHistory history;
    while (std::getline(records, line)) {
        std::wistringstream row(line);
        std::wstring id, extra;
        uint64_t timestamp{};
        if (!(row >> id >> timestamp) || (row >> extra) || !ValidId(id) || !timestamp || timestamp > 2650467743999999999ULL ||
            history.contains(id) || history.size() >= MaxReminderHistory) return {};
        history[id] = timestamp;
    }
    return records.eof() ? history : ReminderHistory{};
}

bool SaveReminderHistory(const std::filesystem::path& path, const ReminderHistory& history, std::wstring_view connection) {
    if (history.size() > MaxReminderHistory) return false;
    std::wstring records = L"wincal-reminders-1\n";
    for (const auto& [id, time] : history) {
        if (!ValidId(id) || !time || time > 2650467743999999999ULL) return false;
        records += id + L" " + std::to_wstring(time) + L"\n";
    }
    DATA_BLOB source{static_cast<DWORD>(records.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(records.data())};
    DATA_BLOB entropy{static_cast<DWORD>(connection.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(const_cast<wchar_t*>(connection.data()))};
    Data encrypted;
    const bool protectedData = CryptProtectData(&source, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.value);
    SecureZeroMemory(records.data(), records.size() * sizeof(wchar_t));
    return protectedData && WriteDataFile(path, encrypted.value.pbData, encrypted.value.cbData);
}

bool DeliverReminder(const TimedEvent& event, uint64_t nowUtc, ReminderHistory& history,
    const std::function<bool(const ReminderHistory&)>& save, const std::function<bool()>& show) {
    if (history.contains(event.id) || !ValidId(event.id)) return false;
    const auto previous = history;
    history[event.id] = nowUtc;
    while (history.size() > MaxReminderHistory) {
        auto oldest = history.end();
        for (auto item = history.begin(); item != history.end(); ++item)
            if (item->first != event.id && (oldest == history.end() || item->second < oldest->second)) oldest = item;
        history.erase(oldest);
    }
    if (!save(history)) { history = previous; return false; }
    if (show()) return true;
    const auto marked = history;
    history = previous;
    if (!save(history)) history = marked;
    return false;
}
