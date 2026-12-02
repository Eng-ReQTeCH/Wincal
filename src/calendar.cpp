#include "calendar.h"
#include "reminder.h"
#include <unknwn.h>
#include <objidl.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <xmllite.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <memory>
#include <string_view>
#include <atomic>

using Microsoft::WRL::ComPtr;
using unique_http = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

namespace {
constexpr size_t MaxResponse = 4 * 1024 * 1024;
constexpr size_t MaxIndexedTitleUnits = 1024 * 1024;
constexpr size_t MaxCalendarEvents = 4096, MaxIcsLines = 32768, MaxIcsLineUnits = 8192, MaxComponentDepth = 32;
constexpr ULONGLONG RequestBudgetMs = 30000;

template<class String> struct ClearString {
    String& value;
    ~ClearString() { SecureZeroMemory(value.data(), value.size() * sizeof(typename String::value_type)); }
};

std::wstring DatePart(const SYSTEMTIME& value) {
    wchar_t output[16];
    swprintf_s(output, L"%04u%02u%02u", value.wYear, value.wMonth, value.wDay);
    return output;
}

std::wstring UtcStamp(const SYSTEMTIME& local, bool includeMidnight = false) {
    SYSTEMTIME utc{};
    if (!TzSpecificLocalTimeToSystemTimeEx(nullptr, &local, &utc)) return {};
    if (includeMidnight) {
        FILETIME stamp{};
        if (!SystemTimeToFileTime(&utc, &stamp)) return {};
        ULARGE_INTEGER ticks{};
        ticks.LowPart = stamp.dwLowDateTime;
        ticks.HighPart = stamp.dwHighDateTime;
        if (ticks.QuadPart < 10000000ULL) return {};
        ticks.QuadPart -= 10000000ULL;
        stamp = {ticks.LowPart, ticks.HighPart};
        if (!FileTimeToSystemTime(&stamp, &utc)) return {};
    }
    wchar_t time[16];
    swprintf_s(time, L"T%02u%02u%02uZ", utc.wHour, utc.wMinute, utc.wSecond);
    return DatePart(utc) + time;
}

std::wstring LocalStamp(std::wstring value) {
    if (value.size() != 16 || value.back() != L'Z') return value;
    SYSTEMTIME utc{}, local{};
    if (swscanf_s(value.c_str(), L"%4hu%2hu%2huT%2hu%2hu%2huZ", &utc.wYear, &utc.wMonth,
        &utc.wDay, &utc.wHour, &utc.wMinute, &utc.wSecond) != 6 ||
        !SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &local)) return {};
    wchar_t time[16];
    swprintf_s(time, L"T%02u%02u%02u", local.wHour, local.wMinute, local.wSecond);
    return DatePart(local) + time;
}

std::wstring Unescape(std::wstring_view value) {
    std::wstring output;
    for (size_t index = 0; index < value.size() && output.size() < 500; ++index) {
        wchar_t character = value[index];
        if (character == L'\\' && index + 1 < value.size()) {
            character = value[++index];
            if (character == L'n' || character == L'N') character = L' ';
        }
        output += character < L' ' ? L' ' : character;
    }
    return output;
}

struct Event {
    std::wstring start, end, title, location, description;
    std::wstring uid;
    uint64_t startUtc{};
    std::wstring duration;
    bool hasDuration{};
    bool cancelled{};
};

// Expanded CalDAV results contain DATE, floating DATE-TIME, or UTC DATE-TIME.
// Keep UTC values in UTC until duration arithmetic is complete: adding elapsed
// hours after conversion to local time is incorrect across a DST transition.
bool ReadStamp(std::wstring_view value, SYSTEMTIME& time) {
    if (value.size() != 8 && value.size() != 15 && value.size() != 16) return false;
    if (value.size() > 8 && (value[8] != L'T' || (value.size() == 16 && value[15] != L'Z'))) return false;
    for (size_t i = 0; i < value.size(); ++i)
        if (i != 8 && i != 15 && (value[i] < L'0' || value[i] > L'9')) return false;
    const auto number = [&](size_t offset, size_t length) {
        WORD result = 0;
        for (size_t i = offset; i < offset + length; ++i) result = result * 10 + value[i] - L'0';
        return result;
    };
    time = {};
    time.wYear = number(0, 4);
    time.wMonth = number(4, 2);
    time.wDay = number(6, 2);
    if (value.size() > 8) {
        time.wHour = number(9, 2);
        time.wMinute = number(11, 2);
        // RFC 5545 permits treating an unsupported leap second as second 59.
        time.wSecond = number(13, 2);
        if (time.wSecond == 60) time.wSecond = 59;
    }
    FILETIME file{};
    return time.wYear <= 9999 && SystemTimeToFileTime(&time, &file);
}

bool DurationEnd(const Event& event, const SYSTEMTIME& start, std::wstring& end) {
    auto value = std::wstring_view(event.duration);
    if (!value.empty() && value.front() == L'+') value.remove_prefix(1);
    if (value.empty() || value.front() != L'P') return false;
    value.remove_prefix(1);
    // Bound arithmetic before multiplication, even for maliciously long values.
    constexpr ULONGLONG MaxSeconds = 315537897599ULL; // Less than 10,000 years.
    ULONGLONG seconds = 0;
    int previous = 0;
    bool inTime = false, timeComponent = false;
    while (!value.empty()) {
        if (value.front() == L'T') {
            if (inTime || event.start.size() == 8) return false;
            inTime = true;
            value.remove_prefix(1);
            continue;
        }
        size_t digits = 0;
        ULONGLONG count = 0;
        while (digits < value.size() && value[digits] >= L'0' && value[digits] <= L'9') {
            const auto digit = value[digits++] - L'0';
            if (count > (MaxSeconds - digit) / 10) return false;
            count = count * 10 + digit;
        }
        if (!digits || digits == value.size()) return false;
        const wchar_t unit = value[digits];
        value.remove_prefix(digits + 1);
        ULONGLONG scale = 0;
        int order = 0;
        if (!inTime && unit == L'W' && !previous && value.empty()) { scale = 604800; order = 1; }
        if (!inTime && unit == L'D') { scale = 86400; order = 2; }
        if (inTime && unit == L'H') { scale = 3600; order = 3; }
        if (inTime && unit == L'M') { scale = 60; order = 4; }
        if (inTime && unit == L'S') { scale = 1; order = 5; }
        if (!scale || order <= previous || (previous == 3 && order == 5) || count > (MaxSeconds - seconds) / scale) return false;
        seconds += count * scale;
        previous = order;
        timeComponent |= inTime;
    }
    if (!seconds || (inTime && !timeComponent)) return false;
    FILETIME file{};
    if (!SystemTimeToFileTime(&start, &file)) return false;
    ULARGE_INTEGER ticks{};
    ticks.LowPart = file.dwLowDateTime;
    ticks.HighPart = file.dwHighDateTime;
    // Both operands are bounded well below the ULONGLONG limit.
    ticks.QuadPart += seconds * 10000000ULL;
    file = {ticks.LowPart, ticks.HighPart};
    SYSTEMTIME finish{};
    if (!FileTimeToSystemTime(&file, &finish) || finish.wYear > 9999) return false;
    end = DatePart(finish);
    if (event.start.size() > 8) {
        wchar_t time[16];
        swprintf_s(time, L"T%02u%02u%02u", finish.wHour, finish.wMinute, finish.wSecond);
        end += time;
        if (event.start.back() == L'Z') end += L'Z';
    }
    return true;
}

bool ReadEvents(std::wstring_view ics, std::vector<Event>& events, bool& limited) {
    const auto limit = [&] { limited = true; return false; };
    std::vector<std::wstring> lines;
    while (!ics.empty()) {
        const auto newline = ics.find(L'\n');
        auto line = ics.substr(0, newline);
        if (line.size() > MaxIcsLineUnits || lines.size() >= MaxIcsLines) return limit();
        ics.remove_prefix(newline == ics.npos ? ics.size() : newline + 1);
        if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
        if (!lines.empty() && !line.empty() && (line.front() == L' ' || line.front() == L'\t')) {
            if (lines.back().size() + line.size() > MaxIcsLineUnits) return limit();
            lines.back().append(line.substr(1));
        } else {
            lines.emplace_back(line);
        }
    }
    Event event;
    std::vector<std::wstring> components;
    bool calendarSeen = false;
    for (const auto& line : lines) {
        if (line.empty()) continue;
        size_t colon = 0;
        bool quoted = false;
        for (; colon < line.size(); ++colon) {
            if (line[colon] == L'"') quoted = !quoted;
            if (!quoted && line[colon] == L':') break;
        }
        if (colon == line.size()) return false;
        auto name = line.substr(0, line.find_first_of(L";:"));
        CharUpperBuffW(name.data(), static_cast<DWORD>(name.size()));
        auto value = line.substr(colon + 1);
        if (name == L"BEGIN" || name == L"END" || name == L"DTSTART" || name == L"DTEND" || name == L"DURATION")
            CharUpperBuffW(value.data(), static_cast<DWORD>(value.size()));
        if (name == L"BEGIN") {
            if (components.size() >= MaxComponentDepth) return limit();
            if (components.empty()) {
                if (value != L"VCALENDAR" || calendarSeen) return false;
                calendarSeen = true;
            } else if (value == L"VCALENDAR" || (value == L"VEVENT" && components.back() != L"VCALENDAR")) return false;
            if (value == L"VEVENT") event = {};
            components.push_back(value);
        } else if (name == L"END") {
            if (components.empty() || components.back() != value) return false;
            if (value == L"VEVENT" && !event.cancelled) {
                SYSTEMTIME start{}, end{};
                if (!ReadStamp(event.start, start)) return false;
                if (event.hasDuration && (!event.end.empty() || !DurationEnd(event, start, event.end))) return false;
                // CalDAV expansion can represent an instantaneous timed event
                // with an explicit DTEND equal to DTSTART. Index it on its
                // start date, just like a timed event without an end. DATE
                // events still require an exclusive end after their start.
                if (!event.end.empty() && (!ReadStamp(event.end, end) || event.end.size() != event.start.size() ||
                    event.end < event.start || (event.start.size() == 8 && event.end == event.start))) return false;
                for (auto* stamp : {&event.start, &event.end})
                    if (stamp->size() > 8 && stamp->substr(13, 2) == L"60") stamp->replace(13, 2, L"59");
                if (event.start.size() > 8) {
                    SYSTEMTIME utc = start;
                    if (event.start.back() != L'Z' && !TzSpecificLocalTimeToSystemTimeEx(nullptr, &start, &utc)) return false;
                    FILETIME file{};
                    if (!SystemTimeToFileTime(&utc, &file)) return false;
                    ULARGE_INTEGER ticks{};
                    ticks.LowPart = file.dwLowDateTime; ticks.HighPart = file.dwHighDateTime;
                    event.startUtc = ticks.QuadPart;
                }
                const bool hasEnd = !event.end.empty();
                event.start = LocalStamp(event.start);
                event.end = LocalStamp(event.end);
                if (event.start.empty() || (hasEnd && event.end.empty())) return false;
                if (events.size() >= MaxCalendarEvents) return limit();
                events.push_back(std::move(event));
            }
            components.pop_back();
        } else if (components.size() == 2 && components.back() == L"VEVENT") {
            if (name == L"DTSTART") event.start = value;
            if (name == L"DTEND") event.end = value;
            if (name == L"DURATION") { event.duration = value; event.hasDuration = true; }
            if (name == L"SUMMARY") event.title = Unescape(value);
            if (name == L"LOCATION") event.location = Unescape(value);
            if (name == L"DESCRIPTION") event.description = Unescape(value);
            if (name == L"UID") { if (value.size() > 1024) return limit(); event.uid = value; }
            if (name == L"STATUS") event.cancelled = _wcsicmp(value.c_str(), L"CANCELLED") == 0;
        }
    }
    return calendarSeen && components.empty();
}

std::wstring NetworkError() {
    return L"Couldn't reach the CalDAV server (Windows error " + std::to_wstring(GetLastError()) + L").";
}

bool OpenXml(const std::string& response, ComPtr<IXmlReader>& xml) {
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(response.data()), static_cast<UINT>(response.size())));
    return stream && SUCCEEDED(CreateXmlReader(IID_PPV_ARGS(&xml), nullptr)) &&
        SUCCEEDED(xml->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) &&
        SUCCEEDED(xml->SetProperty(XmlReaderProperty_MaxElementDepth, 32)) &&
        SUCCEEDED(xml->SetInput(stream.Get()));
}

bool IsCalendarCollection(const std::string& response) {
    ComPtr<IXmlReader> xml;
    if (!OpenXml(response, xml)) return false;
    XmlNodeType node{};
    UINT resourceDepth{};
    bool inResourceType = false, calendar = false;
    HRESULT status;
    while ((status = xml->Read(&node)) == S_OK) {
        if (node != XmlNodeType_Element && node != XmlNodeType_EndElement) continue;
        const wchar_t *name{}, *ns{};
        UINT depth{};
        if (FAILED(xml->GetLocalName(&name, nullptr)) || FAILED(xml->GetNamespaceUri(&ns, nullptr)) ||
            FAILED(xml->GetDepth(&depth))) return false;
        if (inResourceType && depth <= resourceDepth) inResourceType = false;
        if (node != XmlNodeType_Element) continue;
        if (std::wstring_view(ns) == L"DAV:" && std::wstring_view(name) == L"resourcetype" && !xml->IsEmptyElement()) {
            inResourceType = true;
            resourceDepth = depth;
        } else if (inResourceType && depth == resourceDepth + 1 && std::wstring_view(ns) == L"urn:ietf:params:xml:ns:caldav" &&
            std::wstring_view(name) == L"calendar") {
            calendar = true;
        }
    }
    return status == S_FALSE && calendar;
}

struct AsyncDavState {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<DWORD> status{}, error{}, read{};
    std::wstring headers;
    std::string body;
    char buffer[8192]{};
    std::shared_ptr<AsyncDavState> keepAlive;
    ~AsyncDavState() {
        if (event) CloseHandle(event);
        SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t));
        SecureZeroMemory(body.data(), body.size());
        SecureZeroMemory(buffer, sizeof(buffer));
    }
    void Begin() { ResetEvent(event); status = error = read = 0; }
    bool Wait(DWORD expected, ULONGLONG deadline) {
        const auto now = GetTickCount64();
        if (now >= deadline || WaitForSingleObject(event, static_cast<DWORD>(deadline - now)) != WAIT_OBJECT_0) {
            SetLastError(ERROR_WINHTTP_TIMEOUT); return false;
        }
        const auto completed = status.load();
        if (completed == expected) return true;
        SetLastError(completed == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR ? error.load() : ERROR_WINHTTP_INTERNAL_ERROR);
        return false;
    }
};

void CALLBACK DavStatus(HINTERNET, DWORD_PTR context, DWORD status, void* info, DWORD length) noexcept {
    if (!context) return;
    auto* state = reinterpret_cast<AsyncDavState*>(context);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        // WinHTTP guarantees this is the last callback. Keep both the request
        // buffers and context alive through async cancellation until this point.
        auto release = std::move(state->keepAlive);
        return;
    }
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
        state->error = info && length >= sizeof(WINHTTP_ASYNC_RESULT) ? static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError : ERROR_WINHTTP_INTERNAL_ERROR;
    } else if (status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE) state->read = length;
    else if (status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE && status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE) return;
    state->status = status;
    SetEvent(state->event);
}

std::wstring SendDav(HINTERNET server, DWORD flags, const std::wstring& path, LPCWSTR method,
    const std::wstring& headers, const std::string& body, std::string& response, ULONGLONG budgetMs = RequestBudgetMs) {
    const auto state = std::make_shared<AsyncDavState>();
    unique_http request(WinHttpOpenRequest(server, method, path.c_str(), nullptr, nullptr, nullptr, flags), WinHttpCloseHandle);
    const auto deadline = GetTickCount64() + std::min(budgetMs, RequestBudgetMs);
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!state->event || !request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled))) return NetworkError();
    DWORD revocation = WINHTTP_ENABLE_SSL_REVOCATION;
    if ((flags & WINHTTP_FLAG_SECURE) && !WinHttpSetOption(request.get(), WINHTTP_OPTION_ENABLE_FEATURE, &revocation, sizeof(revocation))) return NetworkError();
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(state.get());
    if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
        WinHttpSetStatusCallback(request.get(), DavStatus, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK) return NetworkError();
    state->keepAlive = state;
    state->headers = headers;
    state->body = body;
    state->Begin();
    if (!WinHttpSendRequest(request.get(), state->headers.c_str(), DWORD(-1), state->body.data(), static_cast<DWORD>(state->body.size()), static_cast<DWORD>(state->body.size()), context) && GetLastError() != ERROR_IO_PENDING) return NetworkError();
    if (!state->Wait(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, deadline)) return NetworkError();
    state->Begin();
    if (!WinHttpReceiveResponse(request.get(), nullptr) && GetLastError() != ERROR_IO_PENDING) return NetworkError();
    if (!state->Wait(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, deadline)) return NetworkError();
    DWORD status{}, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr)) return NetworkError();
    if (status == 401 || status == 403) return L"The CalDAV server denied access. Check your login and calendar permissions.";
    if (status != 207) return L"The CalDAV server returned HTTP " + std::to_wstring(status) + L". Check the calendar collection URL.";
    response.clear();
    DWORD read{};
    do {
        state->Begin();
        if (!WinHttpReadData(request.get(), state->buffer, sizeof(state->buffer), nullptr) && GetLastError() != ERROR_IO_PENDING) return NetworkError();
        if (!state->Wait(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, deadline)) return NetworkError();
        read = state->read;
        if (read > sizeof(state->buffer)) return L"The calendar response was invalid.";
        if (response.size() + read > MaxResponse) return L"The calendar response was too large.";
        response.append(state->buffer, read);
    } while (read);
    return {};
}
}

LONG DayKey(SYSTEMTIME day) {
    return day.wYear * 10000L + day.wMonth * 100L + day.wDay;
}

SYSTEMTIME DayFromKey(LONG key) {
    SYSTEMTIME day{};
    day.wYear = static_cast<WORD>(key / 10000);
    day.wMonth = static_cast<WORD>(key / 100 % 100);
    day.wDay = static_cast<WORD>(key % 100);
    return day;
}

SYSTEMTIME AddDays(SYSTEMTIME day, int count) {
    FILETIME file{};
    if (!SystemTimeToFileTime(&day, &file)) return {};
    ULARGE_INTEGER ticks{};
    ticks.LowPart = file.dwLowDateTime;
    ticks.HighPart = file.dwHighDateTime;
    const auto shifted = static_cast<LONGLONG>(ticks.QuadPart) + 864000000000LL * count;
    if (shifted < 0) return {};
    ticks.QuadPart = shifted;
    file = {ticks.LowPart, ticks.HighPart};
    SYSTEMTIME result{};
    FileTimeToSystemTime(&file, &result);
    return result;
}

CalendarSnapshot ParseCalendar(const std::string& response, CalendarRange range, bool includeDetails) {
    const LONG firstDay = DayKey(range.first), endDay = DayKey(range.end);
    if (!firstDay || firstDay >= endDay) return {{}, L"Invalid calendar date range."};
    if (response.empty() || response.size() > MaxResponse) return {{}, L"The CalDAV response was empty or too large."};
    ComPtr<IXmlReader> xml;
    if (!OpenXml(response, xml)) return {{}, L"Couldn't read the CalDAV response."};

    std::vector<Event> events;
    std::wstring calendarData, davStatus;
    bool multistatus = false;
    bool inCalendar = false, inResponse = false, inPropstat = false, inProp = false, inStatus = false;
    bool responseHasData = false, propertyHasData = false, propertySucceeded = false;
    XmlNodeType node{};
    HRESULT status;
    while ((status = xml->Read(&node)) == S_OK) {
        if (node == XmlNodeType_Element || node == XmlNodeType_EndElement) {
            const wchar_t *name{}, *ns{};
            UINT depth{};
            if (FAILED(xml->GetLocalName(&name, nullptr)) || FAILED(xml->GetNamespaceUri(&ns, nullptr)) ||
                FAILED(xml->GetDepth(&depth)) || !name || !ns) return {{}, L"Couldn't read the CalDAV response."};
            const bool opening = node == XmlNodeType_Element;
            // XmlLite reports end-tag depth before popping the element, one
            // level deeper than its corresponding start tag.
            if (!opening && depth) --depth;
            if (node == XmlNodeType_Element && !multistatus) {
                if (depth != 0 || std::wstring_view(ns) != L"DAV:" || std::wstring_view(name) != L"multistatus")
                    return {{}, L"The server returned an invalid CalDAV response."};
                multistatus = true;
            }
            if (std::wstring_view(ns) == L"DAV:") {
                const auto tag = std::wstring_view(name);
                if (tag == L"response" && depth == 1) {
                    if (opening) {
                        if (xml->IsEmptyElement()) return {{}, L"The CalDAV response omitted calendar data."};
                        inResponse = true;
                        responseHasData = false;
                    } else {
                        if (!responseHasData) return {{}, L"The CalDAV response omitted calendar data."};
                        inResponse = false;
                    }
                } else if (inResponse && tag == L"propstat" && depth == 2) {
                    if (opening) {
                        if (xml->IsEmptyElement()) return {{}, L"The CalDAV response omitted property status."};
                        inPropstat = true;
                        propertyHasData = propertySucceeded = false;
                    } else {
                        if (!propertySucceeded) return {{}, L"The CalDAV response omitted property status."};
                        responseHasData |= propertyHasData;
                        inPropstat = false;
                    }
                } else if (inPropstat && tag == L"prop" && depth == 3) {
                    inProp = opening && !xml->IsEmptyElement();
                } else if (inResponse && tag == L"status" && (depth == 2 || (inPropstat && depth == 3))) {
                    if (opening) {
                        if (xml->IsEmptyElement()) return {{}, L"The CalDAV response omitted resource status."};
                        inStatus = true;
                        davStatus.clear();
                    } else {
                        wchar_t protocol[16]{};
                        unsigned code{};
                        if (swscanf_s(davStatus.c_str(), L"%15ls %u", protocol, static_cast<unsigned>(_countof(protocol)), &code) != 2 ||
                            std::wstring_view(protocol).substr(0, 5) != L"HTTP/" || code < 200 || code >= 300)
                            return {{}, L"The CalDAV server could not return all calendar data."};
                        if (inPropstat) propertySucceeded = true;
                        inStatus = false;
                    }
                }
            }
            if (std::wstring_view(ns) == L"urn:ietf:params:xml:ns:caldav" && std::wstring_view(name) == L"calendar-data") {
                if (!inProp || depth != 4) return {{}, L"The server returned an invalid calendar property."};
                if (opening) {
                    if (xml->IsEmptyElement()) return {{}, L"The CalDAV response omitted calendar data."};
                    calendarData.clear();
                    inCalendar = true;
                } else {
                    bool limited = false;
                    if (!ReadEvents(calendarData, events, limited)) return {{}, limited ?
                        L"The calendar data exceeded safe processing limits." : L"The calendar contains an invalid event date or duration."};
                    inCalendar = false;
                    propertyHasData = true;
                }
            }
        } else if ((inCalendar || inStatus) && (node == XmlNodeType_Text || node == XmlNodeType_CDATA || node == XmlNodeType_Whitespace)) {
            const wchar_t* value{};
            UINT length{};
            if (FAILED(xml->GetValue(&value, &length))) return {{}, L"Couldn't read the CalDAV response."};
            (inCalendar ? calendarData : davStatus).append(value, length);
        }
    }
    if (FAILED(status) || !multistatus) return {{}, L"The server returned an invalid CalDAV response."};

    std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) { return a.start < b.start; });
    const auto first = DatePart(range.first);
    CalendarSnapshot result;
    size_t titleUnits = 0, detailUnits = 0;
    constexpr size_t maxDetailUnits = MaxIndexedTitleUnits / 2;
    for (const auto& event : events) {
        const auto stamp = event.start.substr(0, 8);
        if (stamp.size() != 8 || stamp.find_first_not_of(L"0123456789") != stamp.npos) continue;
        auto day = stamp < first ? range.first : DayFromKey(std::stol(stamp));
        if (!DayKey(AddDays(day, 0))) continue;
        const auto title = event.title.empty() ? L"Untitled event" : event.title;
        if (event.startUtc && stamp >= first && std::stol(stamp) < endDay) {
            const auto id = ReminderId(event.uid.empty() ? title : event.uid, event.startUtc);
            if (id.empty()) return {{}, L"Couldn't prepare calendar reminder identifiers."};
            result.timed.push_back({id, title, event.startUtc});
        }
        std::wstring entry = title;
        if (includeDetails) {
            const auto time = [](const std::wstring& stamp) {
                return stamp.substr(9, 2) + L":" + stamp.substr(11, 2);
            };
            if (event.start.size() == 8) entry += L" · All day";
            else {
                entry += L" · " + time(event.start);
                if (!event.end.empty() && event.end != event.start) {
                    entry += L" – " + time(event.end);
                    if (event.end.substr(0, 8) != stamp)
                        entry += L" (" + event.end.substr(0, 4) + L"-" + event.end.substr(4, 2) + L"-" + event.end.substr(6, 2) + L")";
                }
            }
            entry += L'\t';
            entry += event.location.empty() ? L"No location provided" : event.location;
            if (!event.description.empty()) entry += L" · " + event.description;
        }
        for (LONG key = DayKey(day); key && key < endDay; day = AddDays(day, 1), key = DayKey(day)) {
            const auto date = DatePart(day);
            if (date != stamp && event.end <= (event.start.size() == 8 ? date : date + L"T000000")) break;
            titleUnits += title.size() + 10;
            if (titleUnits > MaxIndexedTitleUnits) return {{}, L"The calendar contains too many events to cache."};
            const auto additionalUnits = entry.size() - title.size();
            if (additionalUnits <= maxDetailUnits - detailUnits) {
                detailUnits += additionalUnits;
                result.days[key].push_back(entry);
            } else {
                result.days[key].push_back(title);
            }
        }
    }
    return result;
}

namespace {
struct DavConnection {
    unique_http session{nullptr, WinHttpCloseHandle}, server{nullptr, WinHttpCloseHandle};
    std::wstring headers, host, path;
    size_t depth{};
    DWORD flags{};
    INTERNET_SCHEME scheme{};
    INTERNET_PORT port{};
    ULONGLONG deadline{};

    ~DavConnection() { SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t)); }
    std::wstring Open(const Settings& settings);
    std::wstring Request(LPCWSTR method, const std::wstring& target, char requestDepth,
        const std::string& body, std::string& response) {
        headers[depth] = requestDepth;
        response.clear();
        const auto now = GetTickCount64();
        if (deadline && now >= deadline) return L"The CalDAV request timed out.";
        return SendDav(server.get(), flags, target, method, headers, body, response,
            deadline ? deadline - now : RequestBudgetMs);
    }
};

std::wstring DavConnection::Open(const Settings& settings) {
    URL_COMPONENTS url{sizeof(url)};
    if ((settings.flags & ~KnownSettingsFlags) || settings.reminderMinutes > 1440) return L"The saved connection options are invalid.";
    const auto urlLength = wcsnlen_s(settings.url, _countof(settings.url));
    if (!urlLength || urlLength == _countof(settings.url) ||
        std::any_of(settings.url, settings.url + urlLength, [](wchar_t c) { return c <= L' '; }))
        return L"Enter a calendar URL without control characters or unescaped spaces.";
    url.dwHostNameLength = url.dwUrlPathLength = url.dwExtraInfoLength = url.dwUserNameLength = url.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(settings.url, 0, 0, &url) ||
        (url.nScheme != INTERNET_SCHEME_HTTP && url.nScheme != INTERNET_SCHEME_HTTPS) ||
        !url.dwHostNameLength || !url.dwUrlPathLength || url.dwExtraInfoLength || url.dwUserNameLength || url.dwPasswordLength) {
        return L"Enter an HTTP or HTTPS calendar URL without a query, fragment, or credentials.";
    }
    host.assign(url.lpszHostName, url.dwHostNameLength);
    const bool loopback = host == L"127.0.0.1" || host == L"[::1]" || host == L"::1";
    if (url.nScheme == INTERNET_SCHEME_HTTP && !loopback && !(settings.flags & AllowInsecureHttp))
        return L"HTTP is disabled for this connection. Use HTTPS or explicitly allow unencrypted HTTP in setup.";
    path.assign(url.lpszUrlPath, url.dwUrlPathLength);
    if (path.back() != L'/') path += L'/';
    session.reset(WinHttpOpen(L"wincal", loopback ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC));
    if (!session || !WinHttpSetTimeouts(session.get(), 5000, 5000, 5000, 7000)) return NetworkError();
    DWORD retries = 1;
    if (!WinHttpSetOption(session.get(), WINHTTP_OPTION_CONNECT_RETRIES, &retries, sizeof(retries))) return NetworkError();
    DWORD tls = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &tls, sizeof(tls))) return NetworkError();
    server.reset(WinHttpConnect(session.get(), host.c_str(), url.nPort, 0));
    if (!server) return NetworkError();
    scheme = url.nScheme; port = url.nPort;
    flags = url.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;

    headers = L"Content-Type: application/xml; charset=utf-8\r\nDepth: ";
    depth = headers.size();
    headers += L"1\r\n";
    if (settings.username[0]) {
        std::wstring login = std::wstring(settings.username) + L":" + settings.password;
        const ClearString<std::wstring> clearLogin{login};
        const auto count = WideCharToMultiByte(CP_UTF8, 0, login.data(), static_cast<int>(login.size()), nullptr, 0, nullptr, nullptr);
        std::string utf8(count, '\0');
        const ClearString<std::string> clearUtf8{utf8};
        WideCharToMultiByte(CP_UTF8, 0, login.data(), static_cast<int>(login.size()), utf8.data(), count, nullptr, nullptr);
        SecureZeroMemory(login.data(), login.size() * sizeof(wchar_t));
        DWORD encodedCount = 0;
        CryptBinaryToStringW(reinterpret_cast<const BYTE*>(utf8.data()), count, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &encodedCount);
        std::wstring encoded(encodedCount, L'\0');
        const ClearString<std::wstring> clearEncoded{encoded};
        const bool converted = CryptBinaryToStringW(reinterpret_cast<const BYTE*>(utf8.data()), count, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded.data(), &encodedCount);
        SecureZeroMemory(utf8.data(), utf8.size());
        if (!converted) return L"Couldn't encode the CalDAV credentials.";
        headers.append(L"Authorization: Basic ").append(encoded.data(), encodedCount).append(L"\r\n");
        SecureZeroMemory(encoded.data(), encoded.size() * sizeof(wchar_t));
    }
    return {};
}
}

namespace {
CalendarSnapshot QueryCollection(DavConnection& dav, const std::wstring& path, CalendarRange range, bool includeDetails) {
    // Include zero-duration events exactly at midnight. Results are still
    // filtered to the requested local dates.
    const auto from = UtcStamp(range.first, true);
    const auto to = UtcStamp(range.end);
    if (from.empty() || to.empty()) return {{}, L"Couldn't calculate the calendar date range."};
    const std::wstring timeRange = L" start=\"" + from + L"\" end=\"" + to + L"\"";
    const auto xml = L"<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        L"<D:prop><C:calendar-data><C:expand" + timeRange + L"/></C:calendar-data></D:prop>"
        L"<C:filter><C:comp-filter name=\"VCALENDAR\"><C:comp-filter name=\"VEVENT\"><C:time-range" + timeRange +
        L"/></C:comp-filter></C:comp-filter></C:filter></C:calendar-query>";
    std::string body;
    body.reserve(xml.size());
    for (const auto character : xml) body.push_back(static_cast<char>(character));
    std::string response;
    auto error = dav.Request(L"REPORT", path, '1', body, response);
    if (!error.empty()) return {{}, std::move(error)};
    auto calendar = ParseCalendar(response, range, includeDetails);
    if (!calendar.days.empty() || !calendar.error.empty()) return calendar;

    body = R"(<D:propfind xmlns:D="DAV:"><D:prop><D:resourcetype/></D:prop></D:propfind>)";
    error = dav.Request(L"PROPFIND", path, '0', body, response);
    if (!error.empty()) return {{}, std::move(error)};
    if (!IsCalendarCollection(response)) return {{}, L"This URL does not identify a CalDAV calendar. Use the full calendar collection URL from your provider."};
    return calendar;
}

}

namespace {
struct DavProperties {
    std::wstring href, name, principal;
    std::vector<std::wstring> homes;
    bool isCalendar{};
};

bool ReadDavProperties(const std::string& response, std::vector<DavProperties>& resources) {
    ComPtr<IXmlReader> xml;
    if (!OpenXml(response, xml)) return false;
    constexpr std::wstring_view dav = L"DAV:", caldav = L"urn:ietf:params:xml:ns:caldav";
    std::vector<std::wstring> elements;
    DavProperties resource, properties;
    std::wstring value;
    bool multistatus = false, success = false;
    XmlNodeType node{};
    HRESULT result;
    while ((result = xml->Read(&node)) == S_OK) {
        if (node == XmlNodeType_Element) {
            const wchar_t *name{}, *ns{};
            if (FAILED(xml->GetLocalName(&name, nullptr)) || FAILED(xml->GetNamespaceUri(&ns, nullptr))) return false;
            const std::wstring_view space(ns);
            if (elements.empty()) {
                if (multistatus || space != dav || std::wstring_view(name) != L"multistatus" || xml->IsEmptyElement()) return false;
                multistatus = true;
            }
            if (xml->IsEmptyElement()) {
                if (elements.size() == 5 && elements[4] == L"Dresourcetype" && space == caldav &&
                    std::wstring_view(name) == L"calendar") properties.isCalendar = true;
                continue;
            }
            elements.push_back(std::wstring(space == dav ? L"D" : space == caldav ? L"C" : L"?") + name);
            value.clear();
            if (elements.size() == 2 && elements.back() == L"Dresponse") resource = {};
            if (elements.size() == 3 && elements.back() == L"Dpropstat") { properties = {}; success = false; }
        } else if (node == XmlNodeType_Text || node == XmlNodeType_CDATA || node == XmlNodeType_Whitespace) {
            const wchar_t* text{};
            UINT length{};
            if (FAILED(xml->GetValue(&text, &length)) || length > 2048 || value.size() + length > 2048) return false;
            value.append(text, length);
        } else if (node == XmlNodeType_EndElement && !elements.empty()) {
            const auto& name = elements.back();
            switch (elements.size()) {
            case 2:
                if (name == L"Dresponse" && !resource.href.empty()) {
                    if (resources.size() == 128) return false;
                    resources.push_back(std::move(resource));
                }
                break;
            case 3:
                if (elements[1] != L"Dresponse") break;
                if (name == L"Dhref") resource.href = value;
                if (name == L"Dpropstat" && success) {
                    if (!properties.name.empty()) resource.name = std::move(properties.name);
                    if (!properties.principal.empty()) resource.principal = std::move(properties.principal);
                    resource.homes.insert(resource.homes.end(), properties.homes.begin(), properties.homes.end());
                    resource.isCalendar |= properties.isCalendar;
                }
                break;
            case 4:
                if (elements[1] == L"Dresponse" && elements[2] == L"Dpropstat" && name == L"Dstatus")
                    success = (value.starts_with(L"HTTP/1.1 200") || value.starts_with(L"HTTP/1.0 200")) &&
                        (value.size() == 12 || (value.size() > 12 && value[12] == L' '));
                break;
            case 5:
                if (elements[2] == L"Dpropstat" && elements[3] == L"Dprop" && name == L"Ddisplayname")
                    properties.name = value;
                break;
            case 6:
                if (elements[2] != L"Dpropstat" || elements[3] != L"Dprop") break;
                if (elements[4] == L"Dresourcetype" && name == L"Ccalendar") properties.isCalendar = true;
                if (name == L"Dhref" && elements[4] == L"Dcurrent-user-principal") properties.principal = value;
                if (name == L"Dhref" && elements[4] == L"Ccalendar-home-set") {
                    if (properties.homes.size() == 8) return false;
                    properties.homes.push_back(value);
                }
                break;
            }
            elements.pop_back();
            value.clear();
        }
    }
    return result == S_FALSE && multistatus && elements.empty();
}

std::wstring SameOriginPath(const DavConnection& dav, std::wstring_view href) {
    if (href.empty() || href.size() >= 2048 ||
        std::any_of(href.begin(), href.end(), [](wchar_t c) { return c <= L' ' || c == L'\\' || c == L'?' || c == L'#'; }))
        return {};
    if (href.front() == L'/') return href.starts_with(L"//") ? std::wstring{} : std::wstring(href);
    URL_COMPONENTS url{sizeof(url)};
    url.dwHostNameLength = url.dwUrlPathLength = url.dwExtraInfoLength = url.dwUserNameLength = url.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(href.data(), static_cast<DWORD>(href.size()), 0, &url) ||
        url.nScheme != dav.scheme || url.nPort != dav.port || url.dwExtraInfoLength || url.dwUserNameLength ||
        url.dwPasswordLength || !url.dwHostNameLength || !url.dwUrlPathLength ||
        _wcsicmp(dav.host.c_str(), std::wstring(url.lpszHostName, url.dwHostNameLength).c_str()) != 0)
        return {};
    std::wstring path(url.lpszUrlPath, url.dwUrlPathLength);
    return path.starts_with(L"/") && !path.starts_with(L"//") ? path : std::wstring{};
}
}

CalendarDiscovery DiscoverCalendars(const Settings& settings) {
    DavConnection dav;
    if (auto error = dav.Open(settings); !error.empty()) return {{}, std::move(error)};
    constexpr const char* principalRequest = R"(<D:propfind xmlns:D="DAV:"><D:prop><D:current-user-principal/></D:prop></D:propfind>)";
    constexpr const char* homeRequest = R"(<D:propfind xmlns:D="DAV:" xmlns:C="urn:ietf:params:xml:ns:caldav"><D:prop><C:calendar-home-set/></D:prop></D:propfind>)";
    constexpr const char* listRequest = R"(<D:propfind xmlns:D="DAV:"><D:prop><D:resourcetype/><D:displayname/></D:prop></D:propfind>)";
    std::string response;
    std::vector<DavProperties> resources;
    dav.deadline = GetTickCount64() + 60000;
    const auto find = [&](const std::wstring& path, char depth, const char* body) {
        resources.clear();
        auto error = dav.Request(L"PROPFIND", path, depth, body, response);
        if (error.empty() && !ReadDavProperties(response, resources)) error = L"The server returned invalid discovery data.";
        return error;
    };

    std::vector<std::wstring> homes;
    if (find(dav.path, '0', principalRequest).empty()) {
        std::wstring principal;
        for (const auto& entry : resources) {
            principal = SameOriginPath(dav, entry.principal);
            if (!principal.empty()) break;
        }
        if (!principal.empty() && find(principal, '0', homeRequest).empty()) {
            for (const auto& entry : resources) {
                for (const auto& href : entry.homes) {
                    auto path = SameOriginPath(dav, href);
                    if (path.empty() || std::find(homes.begin(), homes.end(), path) != homes.end()) continue;
                    if (homes.size() == 4) return {{}, L"The server returned too many calendar home collections."};
                    homes.push_back(std::move(path));
                }
            }
        }
    }
    if (homes.empty()) homes.push_back(dav.path);

    CalendarDiscovery discovery;
    const std::wstring startingUrl(settings.url);
    const auto authorityEnd = startingUrl.find(L'/', startingUrl.find(L"://") + 3);
    const auto origin = startingUrl.substr(0, authorityEnd);
    for (const auto& home : homes) {
        if (auto error = find(home, '1', listRequest); !error.empty()) return {{}, std::move(error)};
        for (const auto& entry : resources) {
            if (!entry.isCalendar) continue;
            auto path = SameOriginPath(dav, entry.href);
            if (path.empty()) continue;
            if (path.back() != L'/') path += L'/';
            auto url = origin + path;
            if (url.size() >= std::size(settings.url) ||
                std::any_of(discovery.calendars.begin(), discovery.calendars.end(), [&](const auto& calendar) { return calendar.url == url; }))
                continue;
            auto name = entry.name.empty() ? path : entry.name;
            for (auto& character : name) if (character < L' ') character = L' ';
            discovery.calendars.push_back({std::move(url), std::move(name)});
        }
    }
    if (discovery.calendars.empty()) discovery.error = L"No calendars were found at this CalDAV address.";
    return discovery;
}


CalendarSnapshot QueryCalendar(const Settings& settings, CalendarRange range, bool includeDetails) {
    if (settings.demo) {
        SYSTEMTIME today{};
        GetLocalTime(&today);
        CalendarSnapshot result;
        const LONG key = DayKey(today);
        if (key >= DayKey(range.first) && key < DayKey(range.end))
            result.days[key] = {includeDetails ? L"Sample calendar event · All day\tSample event from setup" : L"Sample calendar event"};
        return result;
    }
    DavConnection dav;
    if (auto error = dav.Open(settings); !error.empty()) return {{}, std::move(error)};
    return QueryCollection(dav, dav.path, range, includeDetails);
}

CalendarSnapshot QueryCalendars(const Settings& settings, const std::vector<std::wstring>& additional, CalendarRange range) {
    if (additional.empty()) return QueryCalendar(settings, range, true);
    DavConnection dav;
    if (auto error = dav.Open(settings); !error.empty()) return {{}, std::move(error)};
    std::vector<std::wstring> paths{dav.path};
    for (const auto& url : additional) {
        auto path = SameOriginPath(dav, url);
        if (path.empty() || path == L"/") return {{}, L"The saved calendar selections must use the same CalDAV server."};
        if (path.back() != L'/') path += L'/';
        if (std::find(paths.begin(), paths.end(), path) != paths.end())
            return {{}, L"The saved calendar selections contain a duplicate."};
        paths.push_back(std::move(path));
    }

    CalendarSnapshot merged;
    for (size_t index = 0; index < paths.size(); ++index) {
        dav.deadline = GetTickCount64() + 12000;
        auto calendar = QueryCollection(dav, paths[index], range, true);
        if (!calendar.error.empty()) {
            merged.failedCalendars |= 1u << index;
            if (!merged.error.empty()) merged.error += L"\n";
            merged.error += L"Calendar " + std::to_wstring(index + 1) + L": " + calendar.error;
            continue;
        }
        merged.synchronizedCalendars |= 1u << index;
        for (auto& [day, entries] : calendar.days) {
            auto& result = merged.days[day];
            for (auto& entry : entries) {
                entry.insert(entry.begin(), static_cast<wchar_t>(L'1' + index));
                entry.insert(entry.begin(), CalendarMarker);
                result.push_back(std::move(entry));
            }
        }
        for (auto& event : calendar.timed) {
            if (index) {
                event.id = ReminderId(paths[index] + L'\0' + event.id, event.startUtc);
                if (event.id.empty()) return {{}, L"Couldn't prepare calendar reminder identifiers."};
            }
            event.calendarNumber = static_cast<unsigned>(index + 1);
            merged.timed.push_back(std::move(event));
        }
    }
    return merged;
}

Agenda ParseAgenda(const std::string& response, SYSTEMTIME day) {
    day = DayFromKey(DayKey(day));
    auto calendar = ParseCalendar(response, {day, AddDays(day, 1)});
    return {std::move(calendar.days[DayKey(day)]), std::move(calendar.error)};
}

Agenda QueryAgenda(const Settings& settings, SYSTEMTIME day) {
    day = DayFromKey(DayKey(day));
    if (settings.demo) return {{L"Sample calendar event"}, {}};
    auto calendar = QueryCalendar(settings, {day, AddDays(day, 1)});
    return {std::move(calendar.days[DayKey(day)]), std::move(calendar.error)};
}
