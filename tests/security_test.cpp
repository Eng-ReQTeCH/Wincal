#include "../src/launcher.cpp"
#include <iostream>

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* message) { if (!value) { std::cerr << message << '\n'; ++failures; } };
    const ComApartment apartment;
    if (FAILED(apartment.result)) return 1;
    const auto directory = fs::temp_directory_path() / (L"wincal-security-test-" + std::to_wstring(GetCurrentProcessId()));
    fs::create_directory(directory);
    const auto path = directory / L"settings.bin";
    const auto protect = [&](Settings& settings, DWORD size) {
        DATA_BLOB source{size, reinterpret_cast<BYTE*>(&settings)}, encrypted{};
        const bool ok = CryptProtectData(&source, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted);
        const bool saved = ok && WriteDataFile(path, encrypted.pbData, encrypted.cbData);
        if (encrypted.pbData) LocalFree(encrypted.pbData);
        return saved;
    };
    Settings settings;
    wcscpy_s(settings.url, L"http://example.invalid/calendar/");
    wcscpy_s(settings.username, L"fixture-user");
    wcscpy_s(settings.password, L"fixture-secret");
    check(protect(settings, LegacySettingsSize), "Legacy settings fixture should be encrypted");
    Settings restored;
    check(ReadSettings(path, restored) && !(restored.flags & AllowInsecureHttp) && restored.reminderMinutes == 5 &&
        (restored.flags & RemindersEnabled), "Legacy settings must migrate without implicitly granting HTTP consent");
    const auto today = DayFromKey(20261128);
    check(QueryAgenda(restored, today).error.find(L"HTTP is disabled") != std::wstring::npos,
        "The native client must block non-loopback HTTP before connecting when consent is absent");
    for (const auto& url : {L"http://localhost/calendar/", L"http://127.0.0.1.example.invalid/calendar/", L"http://[::2]/calendar/"}) {
        wcscpy_s(restored.url, url);
        check(QueryAgenda(restored, today).error.find(L"HTTP is disabled") != std::wstring::npos,
            "DNS names and loopback lookalikes must not receive a loopback HTTP exemption");
    }
    settings.flags |= AllowInsecureHttp | ReminderTitles;
    settings.reminderMinutes = 15;
    check(protect(settings, sizeof(settings)) && ReadSettings(path, restored) && restored.flags == settings.flags && restored.reminderMinutes == 15,
        "Explicit HTTP consent and reminder preferences must round-trip in encrypted settings");
    settings.flags |= 0x80000000;
    check(protect(settings, sizeof(settings)) && !ReadSettings(path, restored), "Unknown settings flags must be rejected");
    settings.flags &= KnownSettingsFlags;
    settings.url[5] = L'\0';
    check(protect(settings, sizeof(settings)) && !ReadSettings(path, restored), "Nonzero data after an embedded settings terminator must be rejected");
    Settings account;
    wcscpy_s(account.url, L"https://example.invalid/calendar/");
    wcscpy_s(account.username, L"fixture");
    wcscpy_s(account.password, L"fixture-secret");
    check(protect(account, LegacySettingsSize), "Legacy cache migration fixture settings should be encrypted");
    std::vector<BYTE> stable, legacy;
    check(ReadSettings(path, restored, &stable, &legacy), "Cache binding contexts must be readable");
    const std::wstring golden = L"7159651fa7c39305558630d4d9ece1403d5f688cb6cd3f783fa47544c8914e5e";
    check(stable.size() == golden.size() * sizeof(wchar_t) &&
        std::equal(stable.begin(), stable.end(), reinterpret_cast<const BYTE*>(golden.data())), "Native cache entropy must match the managed serialization contract");
    DATA_BLOB stableEntropy{static_cast<DWORD>(stable.size()), stable.data()}, legacyEntropy{static_cast<DWORD>(legacy.size()), legacy.data()};
    const auto cachedPath = directory / L"events.bin";
    const CachedCalendar cached{20261101, DayKey(AddDays(DayFromKey(20261101), 271)), {{20261128, {L"Fixture event"}}}};
    std::wstring legacyData = std::to_wstring(cached.first) + L" " + std::to_wstring(cached.end) + L"\n20261128\tFixture event\n";
    DATA_BLOB legacyPlain{static_cast<DWORD>(legacyData.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(legacyData.data())};
    DATA_BLOB legacyEncrypted{};
    check(CryptProtectData(&legacyPlain, nullptr, &legacyEntropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &legacyEncrypted) &&
        WriteDataFile(cachedPath, legacyEncrypted.pbData, legacyEncrypted.cbData),
        "A prior-version encrypted cache should be writable");
    if (legacyEncrypted.pbData) LocalFree(legacyEncrypted.pbData);
    const std::vector<std::wstring> noAdditional;
    const auto logPath = directory / L"migration.txt";
    {
        Settings demo;
        demo.demo = 1;
        std::wofstream status(logPath);
        CalendarSync sync(demo, noAdditional, directory / L"absent.bin", stableEntropy, status);
        const Handle mutex(CreateMutexW(nullptr, FALSE, nullptr));
        const Handle held(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        const Handle release(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        std::thread holder([&] {
            WaitForSingleObject(mutex.get(), INFINITE);
            SetEvent(held.get());
            WaitForSingleObject(release.get(), INFINITE);
            ReleaseMutex(mutex.get());
        });
        WaitForSingleObject(held.get(), INFINITE);
        auto state = std::make_unique<FlyoutState>();
        const auto before = GetTickCount64();
        sync.Tick(*state, mutex.get(), false);
        const auto elapsed = GetTickCount64() - before;
        const bool deferred = state->agendaRevision == 0;
        SetEvent(release.get());
        holder.join();
        check(elapsed < 1000 && deferred, "Shell mutex contention must defer publication without blocking reminder scheduling");
        sync.Tick(*state, mutex.get(), false);
        check(state->agendaRevision != 0, "A deferred publication must be retried after shell mutex contention ends");
        const auto waitForSync = [&](uint64_t previous, bool isOpen) {
            const auto deadline = GetTickCount64() + 2000;
            do {
                sync.Tick(*state, mutex.get(), isOpen);
                if (state->agenda.index.home.lastSuccess > previous) return true;
                Sleep(10);
            } while (GetTickCount64() < deadline);
            return false;
        };
        check(waitForSync(0, false), "The initial demo synchronization must publish a success timestamp");
        const auto firstSuccess = state->agenda.index.home.lastSuccess;
        check(waitForSync(firstSuccess, true), "Opening the flyout must refresh before the scheduled poll");
        const auto openedSuccess = state->agenda.index.home.lastSuccess;
        sync.Tick(*state, mutex.get(), false);
        check(waitForSync(openedSuccess, true), "Reopening the flyout must start another refresh");
    }
    fs::remove(directory / L"absent.bin");
    {
        std::wofstream status(logPath);
        CalendarSync migration(restored, noAdditional, cachedPath, stableEntropy, status, legacyEntropy);
    }
    check(LoadCalendarCache(cachedPath, stableEntropy).days == cached.days, "A legacy cache must migrate without requiring an online refresh");
    account.flags = RemindersEnabled;
    account.reminderMinutes = 15;
    std::vector<BYTE> afterPreferences;
    check(protect(account, sizeof(account)) && ReadSettings(path, restored, &afterPreferences) && afterPreferences == stable,
        "Changing reminder preferences must not invalidate the offline calendar cache");
    wcscpy_s(account.username, L"different-account");
    check(protect(account, sizeof(account)) && ReadSettings(path, restored, &afterPreferences) && afterPreferences != stable,
        "A different calendar account must have a different cache binding");
    fs::remove(cachedPath);
    fs::remove(logPath);
    fs::remove(path);

    const auto original = directory / L"original.bin";
    const auto alias = directory / L"alias.bin";
    const BYTE first[] = {1,2,3}, second[] = {4,5,6};
    check(WriteDataFile(original, first, sizeof(first)), "Atomic data-file fixture should be writable");
    if (CreateHardLinkW(alias.c_str(), original.c_str(), nullptr)) {
        check(WriteDataFile(alias, second, sizeof(second)) && ReadDataFile(original, 3) == std::vector<BYTE>(std::begin(first), std::end(first)),
            "Atomic replacement of a hard link must not overwrite the original file's contents");
        fs::remove(alias);
    } else { std::cout << "Hard-link fixture unavailable on this filesystem.\n"; }
    if (CreateSymbolicLinkW(alias.c_str(), original.c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        check(ReadDataFile(alias, 3).empty() && !WriteDataFile(alias, second, sizeof(second)), "Data reads and writes must reject file reparse points");
        fs::remove(alias);
    } else { std::cout << "Symbolic-link fixture requires Windows Developer Mode or link privilege.\n"; }
    fs::remove(original);
    fs::remove(directory);
    if (!failures) std::cout << "Settings migration, HTTP consent, malformed-settings and file-safety tests passed.\n";
    return failures != 0;
}
