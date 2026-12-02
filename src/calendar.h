#pragma once
#include <windows.h>
#include <map>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>

inline constexpr DWORD AllowInsecureHttp = 1, RemindersEnabled = 2, ReminderSound = 4, ReminderTitles = 8;
inline constexpr DWORD KnownSettingsFlags = AllowInsecureHttp | RemindersEnabled | ReminderSound | ReminderTitles;
inline constexpr size_t LegacySettingsSize = 5636;
inline constexpr unsigned MaxCalendars = 4;
inline constexpr size_t MaxCachedTimedEvents = MaxCalendars * 4096;
inline constexpr wchar_t CalendarMarker = L'\x1f';

inline unsigned CalendarNumber(std::wstring_view entry) {
    return entry.size() >= 2 && entry[0] == CalendarMarker && entry[1] >= L'1' && entry[1] <= L'0' + MaxCalendars
        ? entry[1] - L'0' : 0;
}

struct Settings {
    wchar_t url[2048]{};
    wchar_t username[256]{};
    wchar_t password[512]{};
    DWORD demo{};
    DWORD flags = RemindersEnabled | ReminderSound;
    DWORD reminderMinutes = 5;
};
static_assert(sizeof(Settings) == 5644);

struct TimedEvent {
    std::wstring id, title;
    uint64_t startUtc{};
    unsigned calendarNumber{};
    bool operator==(const TimedEvent&) const = default;
};

struct DiscoveredCalendar {
    std::wstring url, name;
};

struct CalendarDiscovery {
    std::vector<DiscoveredCalendar> calendars;
    std::wstring error;
};

CalendarDiscovery DiscoverCalendars(const Settings& settings);

struct Agenda {
    std::vector<std::wstring> events;
    std::wstring error;
};

struct CalendarRange {
    SYSTEMTIME first, end;
};

struct CalendarSnapshot {
    std::map<LONG, std::vector<std::wstring>> days;
    std::wstring error;
    std::vector<TimedEvent> timed;
    unsigned failedCalendars{}, synchronizedCalendars{};
};

LONG DayKey(SYSTEMTIME day);
SYSTEMTIME DayFromKey(LONG key);
SYSTEMTIME AddDays(SYSTEMTIME day, int count);
CalendarSnapshot QueryCalendar(const Settings& settings, CalendarRange range, bool includeDetails = false);
CalendarSnapshot QueryCalendars(const Settings& settings, const std::vector<std::wstring>& additional, CalendarRange range);
CalendarSnapshot ParseCalendar(const std::string& response, CalendarRange range, bool includeDetails = false);
Agenda QueryAgenda(const Settings& settings, SYSTEMTIME day);
Agenda ParseAgenda(const std::string& response, SYSTEMTIME day);
