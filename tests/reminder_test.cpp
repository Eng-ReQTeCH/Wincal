#include "../src/reminder.h"
#include "../src/secure_file.h"
#include <unknwn.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <appmodel.h>
#include <notificationactivationcallback.h>
#include <propkey.h>
#include <propvarutil.h>
#undef GetCurrentTime
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.UI.Notifications.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <iostream>
#include <fstream>
#include <algorithm>

int main(int count, char** arguments) {
    int failures = 0;
    const auto check = [&](bool value, const char* message) { if (!value) { std::cerr << message << '\n'; ++failures; } };
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        FILETIME file{};
        GetSystemTimeAsFileTime(&file);
        ULARGE_INTEGER now{};
        now.LowPart = file.dwLowDateTime; now.HighPart = file.dwHighDateTime;
        const uint64_t minute = 60 * TicksPerSecond;
        const auto start = now.QuadPart + 5 * minute;
        Settings settings;
        TimedEvent event{ReminderId(L"fixture-uid", start), L"Private event", start};
        check(event.id.size() == 64 && event.id == ReminderId(L"fixture-uid", start) && event.id != ReminderId(L"fixture-uid", start + minute),
            "Reminder identities must be stable and distinguish recurrence instances or rescheduled starts");
        check(DueReminders({event}, settings, now.QuadPart - 1, {}).empty(), "A reminder must not fire before its five-minute lead time");
        check(DueReminders({event}, settings, now.QuadPart, {}).size() == 1, "A timed event should become due five minutes before its start");
        check(DueReminders({event}, settings, start - 1, {}).size() == 1, "A reminder may catch up after sleep while the event is still upcoming");
        check(DueReminders({event}, settings, start + 31 * TicksPerSecond, {}).empty(), "Old events must not produce a reminder storm after resume");
        check(DueReminders({}, settings, now.QuadPart, {}).empty(), "Cancelled events must not produce reminders");
        TimedEvent rescheduled{ReminderId(L"fixture-uid", start + 10 * minute), event.title, start + 10 * minute};
        check(DueReminders({rescheduled}, settings, now.QuadPart, {}).empty(), "Rescheduling must remove the earlier reminder from the current event list");
        check(DueReminders({event, event}, settings, now.QuadPart, {}).size() == 1, "Duplicate expanded instances must produce only one reminder");
        settings.flags &= ~RemindersEnabled;
        check(DueReminders({event}, settings, now.QuadPart, {}).empty(), "Disabled reminders must not fire");
        settings.flags |= RemindersEnabled;
        settings.reminderMinutes = 0;
        check(DueReminders({event}, settings, start + TicksPerSecond, {}).size() == 1, "A zero-minute lead must allow normal timer jitter");
        settings.reminderMinutes = 5;

        std::vector<TimedEvent> flood;
        for (int i = 0; i < 20; ++i) flood.push_back({ReminderId(L"fixture-" + std::to_wstring(i), start), L"Fixture", start});
        const auto batch = DueReminders(flood, settings, now.QuadPart, {});
        check(batch.size() == 3, "A calendar must not flood more than three reminders per minute");
        ReminderHistory history;
        for (const auto& item : batch) history[item.id] = now.QuadPart;
        check(DueReminders(flood, settings, now.QuadPart + TicksPerSecond, history).empty(), "Rate limiting must include prior delivered reminders");
        check(DueReminders({batch[0]}, settings, now.QuadPart - TicksPerSecond, history).empty(), "Clock rollback must not repeat an already delivered reminder");
        check(DueReminders(flood, settings, now.QuadPart + minute, history).size() == 3, "The bounded reminder queue may resume after its rate window");

        auto testHistory = ReminderHistory{};
        bool shown = false;
        check(!DeliverReminder(event, now.QuadPart, testHistory, [](const auto&) { return false; }, [&] { shown = true; return true; }) && !shown && testHistory.empty(),
            "A reminder must not be shown when its deduplication state cannot be saved");
        int saves = 0;
        check(!DeliverReminder(event, now.QuadPart, testHistory, [&](const auto&) { ++saves; return true; }, [] { return false; }) && testHistory.empty() && saves == 2,
            "A rejected Windows notification must roll back the delivery mark for a later retry");
        check(DeliverReminder(event, now.QuadPart, testHistory, [](const auto&) { return true; }, [] { return true; }) && testHistory.contains(event.id),
            "A successful reminder must retain its delivery mark");
        check(!DeliverReminder(event, now.QuadPart, testHistory, [](const auto&) { return true; }, [&] { shown = true; return true; }),
            "Repeated polls must not repeat the same reminder");

        const auto directory = std::filesystem::temp_directory_path() / (L"wincal-reminder-test-" + std::to_wstring(GetCurrentProcessId()));
        std::filesystem::create_directory(directory);
        const auto state = directory / L"history.bin";
        const auto connection = ReminderId(L"fixture-connection", 0);
        check(SaveReminderHistory(state, testHistory, connection), "Delivery history must be saved with DPAPI");
        const auto restored = LoadReminderHistory(state, connection);
        check(restored == testHistory && DueReminders({event}, settings, now.QuadPart, restored).empty(), "Restarting must preserve reminder deduplication");
        check(LoadReminderHistory(state, L"different-connection").empty(), "A different calendar connection must not reuse prior reminder state");
        const auto encrypted = ReadDataFile(state, 128 * 1024);
        const auto* idBytes = reinterpret_cast<const BYTE*>(event.id.data());
        check(std::search(encrypted.begin(), encrypted.end(), idBytes, idBytes + event.id.size() * sizeof(wchar_t)) == encrypted.end(),
            "Reminder identifiers must not be stored as plaintext");

        TimedEvent hostile = event;
        hostile.title = L"<image src=\"https://example.invalid/track\"/> & 'private'";
        const auto generic = ReminderXml(hostile, settings);
        check(generic.find(L"https://") == generic.npos && generic.find(L"private") == generic.npos && generic.find(L"Calendar reminder") != generic.npos,
            "Notification text must be private by default");
        settings.flags |= ReminderTitles;
        const auto titled = ReminderXml(hostile, settings);
        winrt::Windows::Data::Xml::Dom::XmlDocument document;
        document.LoadXml(titled);
        check(document.GetElementsByTagName(L"image").Length() == 0 && titled.find(L"&lt;image") != titled.npos,
            "Calendar titles must be text and cannot inject XML, remote images or commands");
        settings.flags &= ~ReminderSound;
        check(ReminderXml(event, settings).find(L"silent=\"true\"") != std::wstring::npos, "Users must be able to disable reminder audio");
        hostile.title = std::wstring(179, L'A') + L"\xd83d\xde00";
        document.LoadXml(ReminderXml(hostile, settings));

        wchar_t executable[32768]{};
        GetModuleFileNameW(nullptr, executable, _countof(executable));
        const auto shortcut = directory / L"wincal-test.lnk";
        check(RegisterReminderShortcut(executable, shortcut), "The native notification shortcut must be registerable");
        auto link = winrt::create_instance<IShellLinkW>(CLSID_ShellLink);
        winrt::check_hresult(link.as<IPersistFile>()->Load(shortcut.c_str(), STGM_READ));
        PROPVARIANT property{};
        winrt::check_hresult(link.as<IPropertyStore>()->GetValue(PKEY_AppUserModel_ID, &property));
        check(property.vt == VT_LPWSTR && std::wstring(property.pwszVal) == ReminderAppId, "The shortcut must carry wincal's explicit notification identity");
        PropVariantClear(&property);
        wchar_t shortcutArguments[128]{};
        winrt::check_hresult(link->GetArguments(shortcutArguments, _countof(shortcutArguments)));
        check(std::wstring(shortcutArguments) == L"--background", "Notification shortcuts must not contain calendar-derived arguments");
        link = nullptr;
        check(!RemoveReminderShortcut(directory / L"unrelated.exe", shortcut) && std::filesystem::exists(shortcut), "Notification cleanup must not delete an unrelated shortcut");
        check(RemoveReminderShortcut(executable, shortcut) && !std::filesystem::exists(shortcut), "Owned notification shortcuts must be removable");
        if (count == 2 && std::string(arguments[1]) == "--show") {
            UINT32 packageLength = 0;
            const auto packageResult = GetCurrentPackageFullName(&packageLength, nullptr);
            std::cout << "Packaged test-process identity: " << (packageResult == APPMODEL_ERROR_NO_PACKAGE ? "no" : "yes") << '\n';
            DWORD sessionId{};
            ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
            HANDLE token{};
            DWORD container = 0, returned{};
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) { GetTokenInformation(token, TokenIsAppContainer, &container, sizeof(container), &returned); CloseHandle(token); }
            std::cout << "Interactive-session test: " << (sessionId == WTSGetActiveConsoleSessionId() ? "yes" : "no") << "; app-container token: " << (container ? "yes" : "no") << '\n';
            // Explicit integration mode: a single generic notification using a
            // separate app identity. Never change Windows notification policy.
            const auto testAppId = L"wincal.Calendar.Reminders.SmokeTest." + std::to_wstring(GetCurrentProcessId());
            struct RegistryFixture {
                std::wstring path;
                HKEY key{};
                bool owned{};
                RegistryFixture(std::wstring name, bool requireNew) : path(std::move(name)) {
                    DWORD disposition{};
                    winrt::check_win32(RegCreateKeyExW(HKEY_CURRENT_USER, path.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, &disposition));
                    owned = disposition == REG_CREATED_NEW_KEY;
                    if (requireNew && !owned) { RegCloseKey(key); key = nullptr; throw std::runtime_error("Notification test identity is already in use."); }
                }
                void Set(const wchar_t* name, const std::wstring& text) {
                    winrt::check_win32(RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))));
                }
                ~RegistryFixture() { if (key) RegCloseKey(key); if (owned) RegDeleteTreeW(HKEY_CURRENT_USER, path.c_str()); }
            };
            const std::wstring activator = L"{31919531-6065-48B8-AC45-121AAABCF050}";
            RegistryFixture identity(L"Software\\Classes\\AppUserModelId\\" + testAppId, true);
            identity.Set(L"DisplayName", L"wincal reminder test");
            identity.Set(L"CustomActivator", activator);
            RegistryFixture server(L"Software\\Classes\\CLSID\\" + activator, false);
            if (server.owned) {
                HKEY command{};
                winrt::check_win32(RegCreateKeyExW(server.key, L"LocalServer32", 0, nullptr, 0, KEY_WRITE, nullptr, &command, nullptr));
                const auto path = L"\"" + (std::filesystem::path(executable).parent_path() / L"Win11CalendarNative.exe").wstring() + L"\" --toast-server";
                const auto written = RegSetValueExW(command, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE*>(path.c_str()), static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(command);
                winrt::check_win32(written);
            }
            PWSTR programs{};
            winrt::check_hresult(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &programs));
            const auto liveShortcut = std::filesystem::path(programs) / (L"wincal reminder smoke " + std::to_wstring(GetCurrentProcessId()) + L".lnk");
            CoTaskMemFree(programs);
            check(!std::filesystem::exists(liveShortcut) && RegisterReminderShortcut(executable, liveShortcut, testAppId), "The native toast fixture needs a Start-menu identity");
            struct ShortcutFixture {
                std::filesystem::path executable, path;
                std::wstring appId;
                ~ShortcutFixture() { try { winrt::Windows::UI::Notifications::ToastNotificationManager::History().Clear(appId); } catch (...) {} RemoveReminderShortcut(executable, path); }
            } cleanup{executable, liveShortcut, testAppId};
            Sleep(1500);
            Settings smoke;
            TimedEvent sample{ReminderId(L"smoke-test", start), L"", start};
            std::wstring error;
            const bool sent = ShowReminder(sample, smoke, error, testAppId);
            check(sent, "Windows must accept the native reminder notification");
            if (!sent) std::wcerr << error << L'\n';
            Sleep(2000);
            const auto notifications = winrt::Windows::UI::Notifications::ToastNotificationManager::History().GetHistory(testAppId);
            bool found = false;
            for (const auto& notification : notifications) if (notification.Tag() == sample.id.substr(0, 16)) found = true;
            check(found, "The native reminder must be retained in Windows notification history");
            const auto activation = winrt::create_instance<INotificationActivationCallback>(ReminderActivatorId, CLSCTX_LOCAL_SERVER);
            check(SUCCEEDED(activation->Activate(testAppId.c_str(), L"ignored fixture data", nullptr, 0)),
                "The installed native COM activation path must complete without executing notification arguments");
            winrt::Windows::UI::Notifications::ToastNotificationManager::History().Clear(testAppId);
            check(RemoveReminderShortcut(executable, liveShortcut), "The native toast fixture shortcut must be removed");
        }
        std::filesystem::remove(state);
        std::filesystem::remove(directory);
        if (!failures) std::cout << "Reminder timing, privacy, deduplication, rate limits, persistence and shortcut tests passed.\n";
        return failures != 0;
    } catch (const winrt::hresult_error& error) {
        std::wcerr << L"Reminder test HRESULT: " << std::hex << static_cast<unsigned>(error.code()) << L" " << error.message().c_str() << L'\n';
        return 1;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
