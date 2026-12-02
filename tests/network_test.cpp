#include <winsock2.h>
#include "../src/calendar.cpp"
#include <thread>
#include <functional>
#include <iostream>

namespace {
struct SlowServer {
    SOCKET listener = INVALID_SOCKET;
    std::thread worker;
    std::atomic_bool stop{};
    INTERNET_PORT port{};
    explicit SlowServer(bool body, std::function<std::string(const std::string&)> respond = {}) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, SOMAXCONN))
            throw std::runtime_error("Could not create loopback cancellation fixture");
        int size = sizeof(address);
        getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        worker = std::thread([this, body, respond = std::move(respond)] {
            while (!stop) {
                const auto client = accept(listener, nullptr, nullptr);
                if (client == INVALID_SOCKET) break;
                DWORD timeout = 1000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                char request[8192];
                const int received = recv(client, request, sizeof(request), 0);
                if (received > 0 && respond) {
                    const auto response = respond(std::string(request, received));
                    send(client, response.data(), static_cast<int>(response.size()), 0);
                } else if (received > 0) {
                    const std::string prefix = body ? "HTTP/1.1 207 Multi-Status\r\nContent-Length: 100000\r\n\r\n " :
                        "HTTP/1.1 207 Multi-Status\r\nX-Slow: ";
                    send(client, prefix.data(), static_cast<int>(prefix.size()), 0);
                    for (int i = 0; i < 5 && !stop; ++i) Sleep(20);
                }
                closesocket(client);
            }
        });
    }
    ~SlowServer() { stop = true; shutdown(listener, SD_BOTH); closesocket(listener); if (worker.joinable()) worker.join(); }
};
}

int main() {
    WSADATA sockets{};
    if (WSAStartup(MAKEWORD(2,2), &sockets)) return 1;
    int failures = 0;
    const auto batch = [&](bool body, int count) {
        SlowServer fixture(body);
        unique_http session(WinHttpOpen(L"wincal cancellation test", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC), WinHttpCloseHandle);
        unique_http server(WinHttpConnect(session.get(), L"127.0.0.1", fixture.port, 0), WinHttpCloseHandle);
        for (int i = 0; i < count; ++i) {
            std::string request = "fixture", response;
            const auto before = GetTickCount64();
            const auto error = SendDav(server.get(), 0, L"/fixture", L"REPORT", L"Content-Type: application/xml\r\n", request, response, 80);
            if (error.empty() || GetTickCount64() - before > 2000) { std::cerr << "Repeated async cancellation did not return promptly\n"; ++failures; }
        }
    };
    try {
        const std::string discoveryXml = R"(<d:multistatus xmlns:d="DAV:" xmlns:c="urn:ietf:params:xml:ns:caldav">
          <d:response><d:href>/home/calendar/</d:href>
            <d:propstat><d:prop><d:displayname>Personal</d:displayname><d:resourcetype><d:collection/><c:calendar/></d:resourcetype></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat>
            <d:propstat><d:prop><d:displayname>Incorrect</d:displayname></d:prop><d:status>HTTP/1.1 404 Not Found</d:status></d:propstat>
          </d:response></d:multistatus>)";
        std::vector<DavProperties> properties;
        if (!ReadDavProperties(discoveryXml, properties) || properties.size() != 1 ||
            properties.front().href != L"/home/calendar/" || properties.front().name != L"Personal" || !properties.front().isCalendar) {
            std::cerr << "Calendar discovery must use successful DAV properties only\n";
            ++failures;
        }
        DavConnection origin;
        origin.scheme = INTERNET_SCHEME_HTTPS;
        origin.host = L"calendar.invalid";
        origin.port = 443;
        if (SameOriginPath(origin, L"https://calendar.invalid/home/") != L"/home/" ||
            !SameOriginPath(origin, L"https://other.invalid/calendar/").empty() ||
            !SameOriginPath(origin, L"http://calendar.invalid/calendar/").empty() ||
            !SameOriginPath(origin, L"https://calendar.invalid:8443/calendar/").empty() ||
            !SameOriginPath(origin, L"//other.invalid/calendar/").empty()) {
            std::cerr << "Discovery must keep requests on the configured scheme, host and port\n";
            ++failures;
        }
        using namespace std::string_literals;
        const std::string head = "HTTP/1.1 207 Multi-Status\r\nConnection: close\r\nContent-Length: ";
        const auto responseFor = [&](const std::string& xml) { return head + std::to_string(xml.size()) + "\r\n\r\n" + xml; };
        const auto xml = [](const std::string& inner) {
            return "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">" + inner + "</d:multistatus>";
        };
        const auto resource = [](const std::string& path, const std::string& property) {
            return "<d:response><d:href>" + path + "</d:href><d:propstat><d:prop>" + property +
                "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>";
        };
        const auto calendarType = "<d:resourcetype><c:calendar/></d:resourcetype>"s;
        const auto eventData = "<c:calendar-data><![CDATA[BEGIN:VCALENDAR\nBEGIN:VEVENT\n"
            "UID:fixture\nSUMMARY:Meeting\nDTSTART:20261117T110000\nEND:VEVENT\nEND:VCALENDAR]]></c:calendar-data>"s;
        std::atomic_bool failSecond{};
        SlowServer calendars(false, [&](const std::string& request) {
            if (request.starts_with("PROPFIND /dav/ "))
                return responseFor(xml(resource("/dav/", "<d:current-user-principal><d:href>/principal/</d:href></d:current-user-principal>")));
            if (request.starts_with("PROPFIND /principal/ "))
                return responseFor(xml(resource("/principal/", "<c:calendar-home-set><d:href>/home/</d:href></c:calendar-home-set>")));
            if (request.starts_with("PROPFIND /home/ "))
                return responseFor(xml(resource("/home/one/", calendarType + "<d:displayname>Personal</d:displayname>") +
                    resource("/home/two/", calendarType + "<d:displayname>Work</d:displayname>")));
            if (request.starts_with("REPORT /home/one/ "))
                return responseFor(xml(resource("/home/one/event.ics", eventData)));
            if (request.starts_with("REPORT /home/two/ ") && !failSecond)
                return responseFor(xml(resource("/home/two/event.ics", eventData)));
            return "HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"s;
        });
        Settings settings;
        const auto base = L"http://127.0.0.1:" + std::to_wstring(calendars.port);
        wcscpy_s(settings.url, (base + L"/dav/").c_str());
        const auto discovered = DiscoverCalendars(settings);
        if (!discovered.error.empty() || discovered.calendars.size() != 2 ||
            discovered.calendars.front().url != base + L"/home/one/" || discovered.calendars.back().name != L"Work") {
            std::cerr << "Discovery must handle the principal, calendar home and collection listing end to end\n";
            ++failures;
        }
        wcscpy_s(settings.url, (base + L"/home/one/").c_str());
        const std::vector<std::wstring> additional{base + L"/home/two/"};
        const CalendarRange range{DayFromKey(20261117), DayFromKey(20261118)};
        const auto merged = QueryCalendars(settings, additional, range);
        if (!merged.error.empty() || merged.synchronizedCalendars != 3 ||
            merged.timed.size() != 2 || merged.timed.front().id == merged.timed.back().id) {
            std::cerr << "Selected collections must merge without collapsing identical UIDs from different calendars\n";
            ++failures;
        }
        failSecond = true;
        const auto partial = QueryCalendars(settings, additional, range);
        if (partial.error.empty() || partial.synchronizedCalendars != 1 || partial.failedCalendars != 2 || partial.timed.size() != 1) {
            std::cerr << "A failed collection must leave healthy updates available\n";
            ++failures;
        }
        batch(false, 5);
        batch(true, 5);
        Sleep(500);
        DWORD before{}, after{};
        GetProcessHandleCount(GetCurrentProcess(), &before);
        batch(false, 20);
        batch(true, 20);
        Sleep(1000);
        GetProcessHandleCount(GetCurrentProcess(), &after);
        if (after > before + 8) { std::cerr << "Async cancellation leaked process handles\n"; ++failures; }
        unique_http session(WinHttpOpen(L"wincal failure test", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, WINHTTP_FLAG_ASYNC), WinHttpCloseHandle);
        unique_http server(WinHttpConnect(session.get(), L"127.0.0.1", 0, 0), WinHttpCloseHandle);
        if (server) {
            std::string request, response;
            if (SendDav(server.get(), 0, L"/fixture", L"REPORT", L"", request, response, 80).empty()) { ++failures; std::cerr << "Failed connections must not return success\n"; }
        }
        if (!failures) std::cout << "Async header/read cancellation, failure and handle-lifetime tests passed.\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; ++failures; }
    WSACleanup();
    return failures != 0;
}
