#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

// Shared by the launcher and the flyout DLL. Every field is a value or an
// offset into the text buffer so it is valid in either process.
inline constexpr int MaxAgendaDays = 512;
inline constexpr int MaxDayText = 4096;

struct AgendaCoverage {
    LONG first, end;
    wchar_t error[256];
    uint64_t lastSuccess;

    bool Contains(LONG day) const { return first && first <= day && day < end; }
};

struct AgendaEntry {
    LONG day;
    uint32_t offset, length;
};

struct AgendaIndex {
    AgendaCoverage home, extra;
    LONG homeQueryFirst, homeQueryEnd;
    uint32_t count, textLength;
    AgendaEntry days[MaxAgendaDays];

    bool IsValid() const {
        constexpr uint64_t maxFileTime = 2650467743999999999ULL;
        if (home.lastSuccess > maxFileTime || extra.lastSuccess > maxFileTime) return false;
        if (count > MaxAgendaDays || textLength > MaxAgendaDays * MaxDayText || home.error[255] || extra.error[255]) return false;
        const auto validDay = [](LONG key) {
            if (key < 16010101 || key > 99991231) return false;
            const int year = key / 10000, month = key / 100 % 100, day = key % 100;
            constexpr int lengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
            return month >= 1 && month <= 12 && day >= 1 &&
                day <= lengths[month - 1] + (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
        };
        const auto validRange = [&](LONG first, LONG end) { return (!first && !end) || (validDay(first) && validDay(end) && first < end); };
        if (!validRange(home.first, home.end) || !validRange(extra.first, extra.end) || !validRange(homeQueryFirst, homeQueryEnd)) return false;
        LONG previous = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const auto& entry = days[i];
            if (!validDay(entry.day) || entry.day <= previous || !entry.length || entry.length > MaxDayText ||
                entry.offset > textLength || entry.length > textLength - entry.offset ||
                (!home.Contains(entry.day) && !extra.Contains(entry.day))) return false;
            previous = entry.day;
        }
        return true;
    }

    const AgendaEntry* Find(LONG day) const {
        if (!IsValid()) return nullptr;
        const auto end = days + count;
        const auto entry = std::lower_bound(days, end, day,
            [](const AgendaEntry& current, LONG key) { return current.day < key; });
        return entry != end && entry->day == day ? entry : nullptr;
    }

    std::wstring TextForDay(LONG day, const wchar_t* text) const {
        if (!IsValid() || (textLength && !text)) return L"Calendar data is unavailable. Please reopen the calendar.";
        const auto& coverage = (homeQueryFirst <= day && day < homeQueryEnd) || home.Contains(day) ? home : extra;
        const bool cached = home.Contains(day) || extra.Contains(day);
        std::wstring status;
        if (*coverage.error) {
            if (!cached) return coverage.error;
            status = L"Refresh failed: ";
            status += coverage.error;
            status += L"\nShowing saved calendar data.\n\n";
        }
        if (const auto entry = Find(day)) return status + std::wstring(text + entry->offset, entry->length);
        if (cached) return status + L"No events on this date.";
        return L"Loading calendar events…";
    }
};

struct SharedAgenda {
    AgendaIndex index;
    wchar_t text[MaxAgendaDays * MaxDayText];
};
