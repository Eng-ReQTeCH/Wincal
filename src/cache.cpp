#include "cache.h"
#include "secure_file.h"
#include <fstream>
#include <sstream>

namespace {
constexpr size_t MaxCacheBytes = 8 * 1024 * 1024;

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
    index.homeQueryFirst = DayKey(query.first);
    index.homeQueryEnd = DayKey(query.end);
    wcsncpy_s(index.home.error, homeError.c_str(), _TRUNCATE);
    wcsncpy_s(index.extra.error, extraError.c_str(), _TRUNCATE);

    const auto append = [&](LONG day, const std::vector<std::wstring>& titles) {
        if (titles.empty() || index.count == MaxAgendaDays) return;
        constexpr std::wstring_view truncated = L"\nMore events are available in your calendar.";
        std::wstring text;
        for (const auto& title : titles) {
            if (text.size() + title.size() + 1 > MaxDayText - truncated.size()) {
                text += truncated;
                break;
            }
            if (!text.empty()) text += L'\n';
            text += title;
        }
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
    std::wstring line;
    size_t titleCount = 0;
    while (std::getline(records, line)) {
        if (line.starts_with(L"R\t")) {
            if (line.size() > 600 || calendar.timed.size() >= 4096) return {};
            const auto separator = line.find(L'\t', 2);
            const auto titleAt = separator == line.npos ? line.npos : line.find(L'\t', separator + 1);
            if (separator != 66 || titleAt == line.npos || titleAt + 1 == line.size()) return {};
            const auto id = line.substr(2, 64);
            if (id.find_first_not_of(L"0123456789abcdef") != id.npos) return {};
            const auto stamp = line.substr(separator + 1, titleAt - separator - 1);
            if (stamp.empty() || stamp.size() > 19 || stamp.find_first_not_of(L"0123456789") != stamp.npos) return {};
            uint64_t ticks{};
            for (const auto character : stamp) {
                if (ticks > (2650467743999999999ULL - (character - L'0')) / 10) return {};
                ticks = ticks * 10 + character - L'0';
            }
            if (!ticks) return {};
            calendar.timed.push_back({id, line.substr(titleAt + 1), ticks});
            continue;
        }
        if (++titleCount > 100000 || line.size() <= 9 || line.size() > 509 || line[8] != L'\t' ||
            line.find_first_not_of(L"0123456789") != 8) return {};
        const LONG day = std::stol(line.substr(0, 8));
        if (!calendar.Contains(day) || DayKey(AddDays(DayFromKey(day), 0)) != day) return {};
        calendar.days[day].push_back(line.substr(9));
    }
    return calendar;
}

bool SaveCalendarCache(const std::filesystem::path& path, const DATA_BLOB& entropy, const CachedCalendar& calendar) {
    std::wstring records = std::to_wstring(calendar.first) + L" " + std::to_wstring(calendar.end) + L"\n";
    for (const auto& [day, titles] : calendar.days) {
        for (const auto& title : titles) {
            records += std::to_wstring(day) + L"\t" + title + L"\n";
            if (records.size() * sizeof(wchar_t) > MaxCacheBytes / 2) return false;
        }
    }
    if (calendar.timed.size() > 4096) return false;
    for (const auto& event : calendar.timed) {
        if (event.id.size() != 64 || event.id.find_first_not_of(L"0123456789abcdef") != event.id.npos ||
            !event.startUtc || event.startUtc > 2650467743999999999ULL || event.title.empty() || event.title.size() > 500 || event.title.find_first_of(L"\r\n\t") != event.title.npos) return false;
        records += L"R\t" + event.id + L"\t" + std::to_wstring(event.startUtc) + L"\t" + event.title + L"\n";
        if (records.size() * sizeof(wchar_t) > MaxCacheBytes / 2) return false;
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
