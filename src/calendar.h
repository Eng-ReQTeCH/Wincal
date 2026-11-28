#pragma once
#include <windows.h>
#include <map>
#include <string>
#include <vector>
#include <cstdint>

inline constexpr DWORD AllowInsecureHttp = 1, RemindersEnabled = 2, ReminderSound = 4, ReminderTitles = 8;
inline constexpr DWORD KnownSettingsFlags = AllowInsecureHttp | RemindersEnabled | ReminderSound | ReminderTitles;
inline constexpr size_t LegacySettingsSize = 5636;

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
    bool operator==(const TimedEvent&) const = default;
};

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
};

LONG DayKey(SYSTEMTIME day);
SYSTEMTIME DayFromKey(LONG key);
SYSTEMTIME AddDays(SYSTEMTIME day, int count);
CalendarSnapshot QueryCalendar(const Settings& settings, CalendarRange range);
CalendarSnapshot ParseCalendar(const std::string& response, CalendarRange range);
Agenda QueryAgenda(const Settings& settings, SYSTEMTIME day);
Agenda ParseAgenda(const std::string& response, SYSTEMTIME day);
