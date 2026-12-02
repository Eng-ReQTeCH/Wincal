#include "cache.h"
#include "secure_file.h"
#include <fstream>
#include <sstream>

namespace {
constexpr size_t MaxCacheBytes = 32 * 1024 * 1024;

struct ProtectedBuffer {
    DATA_BLOB blob{};
    ~ProtectedBuffer() {
        if (!blob.pbData) return;
        SecureZeroMemory(blob.pbData, blob.cbData);
        LocalFree(blob.pbData);
    }
};
}

AgendaPublication PrepareAgenda(CalendarRange query, const CachedCalendar& home, const CachedCalendar& extra,
    const std::wstring& homeError, const std::wstring& extraError) {
    AgendaPublication result;
    auto& index = result.index;
    index.home.first = home.first;
    index.home.end = home.end;
    index.extra.first = extra.first;
    index.extra.end = extra.end;
    index.home.lastSuccess = home.lastSuccess;
    index.extra.lastSuccess = extra.lastSuccess;
    index.homeQueryFirst = DayKey(query.first);
    index.homeQueryEnd = DayKey(query.end);
    wcsncpy_s(index.home.error, homeError.c_str(), _TRUNCATE);
    wcsncpy_s(index.extra.error, extraError.c_str(), _TRUNCATE);

    const auto append = [&](LONG day, const std::vector<std::wstring>& titles) {
        if (titles.empty() || index.count == MaxAgendaDays) return;
        constexpr std::wstring_view truncated = L"\nMore events are available in your calendar.";
        size_t summaryUnits = 0, included = 0;
        for (const auto& entry : titles) {
            const size_t summary = std::wstring_view(entry).substr(0, entry.find(L'\t')).size();
            if (summaryUnits + summary + (included != 0) > MaxDayText - truncated.size()) break;
            summaryUnits += summary + (included != 0);
            ++included;
        }
        size_t detailBudget = MaxDayText - summaryUnits - (included < titles.size() ? truncated.size() : 0);
        std::wstring text;
        for (size_t i = 0; i < included; ++i) {
            const std::wstring_view entry = titles[i];
            const auto summary = entry.substr(0, entry.find(L'\t'));
            if (i) text += L'\n';
            text += summary;
            const auto detail = entry.substr(summary.size());
            if (detail.size() <= detailBudget) {
                text += detail;
                detailBudget -= detail.size();
            }
        }
        if (included < titles.size()) text += truncated;
        index.days[index.count++] = {day, static_cast<uint32_t>(result.text.size()), static_cast<uint32_t>(text.size())};
        result.text.insert(result.text.end(), text.begin(), text.end());
    };
    for (const auto& [day, titles] : home.days) append(day, titles);
    for (const auto& [day, titles] : extra.days)
        if (!home.Contains(day)) append(day, titles);
    std::sort(index.days, index.days + index.count,
        [](const AgendaEntry& a, const AgendaEntry& b) { return a.day < b.day; });
    index.textLength = static_cast<uint32_t>(result.text.size());
    return result;
}

CachedCalendar LoadCalendarCache(const std::filesystem::path& path, const DATA_BLOB& entropy) {
    auto encrypted = ReadDataFile(path, MaxCacheBytes);
    if (encrypted.empty()) return {};
    DATA_BLOB data{static_cast<DWORD>(encrypted.size()), encrypted.data()}, context = entropy;
    ProtectedBuffer clear;
    if (!CryptUnprotectData(&data, nullptr, &context, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &clear.blob) ||
        !clear.blob.cbData || clear.blob.cbData % sizeof(wchar_t)) return {};

    std::wistringstream records(std::wstring(reinterpret_cast<wchar_t*>(clear.blob.pbData),
        clear.blob.cbData / sizeof(wchar_t)));
    CachedCalendar calendar;
    std::wstring header;
    if (!std::getline(records, header)) return {};
    std::wistringstream fields(header);
    if (!(fields >> calendar.first >> calendar.end) || calendar.first >= calendar.end ||
        DayKey(AddDays(DayFromKey(calendar.first), CacheDaysBeforeToday + CacheDaysAfterToday + 1)) != calendar.end) return {};
    fields >> std::ws;
    if (!fields.eof()) {
        if (!(fields >> calendar.lastSuccess) || calendar.lastSuccess > 2650467743999999999ULL) return {};
        fields >> std::ws;
        if (!fields.eof()) return {};
    }
    std::wstring line;
    size_t titleCount = 0;
    while (std::getline(records, line)) {
        if (line.starts_with(L"R")) {
            const bool tagged = line.size() > 2 && line[1] >= L'1' && line[1] <= L'0' + MaxCalendars && line[2] == L'\t';
            if (!tagged && !line.starts_with(L"R\t")) return {};
            if (line.size() > 601 || calendar.timed.size() >= MaxCachedTimedEvents) return {};
            const size_t start = tagged ? 3 : 2;
            const auto separator = line.find(L'\t', start);
            const auto titleAt = separator == line.npos ? line.npos : line.find(L'\t', separator + 1);
            if (separator != start + 64 || titleAt == line.npos || titleAt + 1 == line.size()) return {};
            const auto id = line.substr(start, 64);
            if (id.find_first_not_of(L"0123456789abcdef") != id.npos) return {};
            const auto stamp = line.substr(separator + 1, titleAt - separator - 1);
            if (stamp.empty() || stamp.size() > 19 || stamp.find_first_not_of(L"0123456789") != stamp.npos) return {};
            uint64_t ticks{};
            for (const auto character : stamp) {
                if (ticks > (2650467743999999999ULL - (character - L'0')) / 10) return {};
                ticks = ticks * 10 + character - L'0';
            }
            if (!ticks) return {};
            calendar.timed.push_back({id, line.substr(titleAt + 1), ticks, tagged ? static_cast<unsigned>(line[1] - L'0') : 0});
            continue;
        }
        if (++titleCount > MaxCalendars * 105000 || line.size() <= 9 || line.size() > 1609 || line[8] != L'\t' ||
            line.find_first_not_of(L"0123456789") != 8) return {};
        const LONG day = std::stol(line.substr(0, 8));
        if (!calendar.Contains(day) || DayKey(AddDays(DayFromKey(day), 0)) != day) return {};
        auto entry = line.substr(9);
        const auto detail = entry.find(L'\t');
        if (detail == entry.npos ? entry.size() > 502 :
            (!detail || detail > 562 || detail + 1 == entry.size() || entry.find(L'\t', detail + 1) != entry.npos)) return {};
        calendar.days[day].push_back(std::move(entry));
    }
    return calendar;
}

bool SaveCalendarCache(const std::filesystem::path& path, const DATA_BLOB& entropy, const CachedCalendar& calendar) {
    std::wstring records = std::to_wstring(calendar.first) + L" " + std::to_wstring(calendar.end) + L" " + std::to_wstring(calendar.lastSuccess) + L"\n";
    for (const auto& [day, titles] : calendar.days) {
        for (const auto& title : titles) {
            records += std::to_wstring(day) + L"\t" + title + L"\n";
            if (records.size() * sizeof(wchar_t) > MaxCacheBytes - 64 * 1024) return false;
        }
    }
    if (calendar.timed.size() > MaxCachedTimedEvents) return false;
    for (const auto& event : calendar.timed) {
        if (event.id.size() != 64 || event.id.find_first_not_of(L"0123456789abcdef") != event.id.npos ||
            !event.startUtc || event.startUtc > 2650467743999999999ULL || event.title.empty() || event.title.size() > 500 || event.title.find_first_of(L"\r\n\t") != event.title.npos) return false;
        if (event.calendarNumber > MaxCalendars) return false;
        records += L'R';
        if (event.calendarNumber) records += static_cast<wchar_t>(L'0' + event.calendarNumber);
        records += L"\t" + event.id + L"\t" + std::to_wstring(event.startUtc) + L"\t" + event.title + L"\n";
        if (records.size() * sizeof(wchar_t) > MaxCacheBytes - 64 * 1024) return false;
    }
    DATA_BLOB clear{static_cast<DWORD>(records.size() * sizeof(wchar_t)), reinterpret_cast<BYTE*>(records.data())};
    DATA_BLOB context = entropy;
    ProtectedBuffer encrypted;
    const bool protectedData =
        CryptProtectData(&clear, nullptr, &context, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob);
    SecureZeroMemory(clear.pbData, clear.cbData);
    if (!protectedData) return false;

    return WriteDataFile(path, encrypted.blob.pbData, encrypted.blob.cbData);
}
