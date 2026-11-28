#include <winsock2.h>
#include "../src/calendar.cpp"
#include <thread>
#include <iostream>

namespace {
struct SlowServer {
    SOCKET listener = INVALID_SOCKET;
    std::thread worker;
    std::atomic_bool stop{};
    INTERNET_PORT port{};
    explicit SlowServer(bool body) {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (listener == INVALID_SOCKET || bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) || listen(listener, SOMAXCONN))
            throw std::runtime_error("Could not create loopback cancellation fixture");
        int size = sizeof(address);
        getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
        port = ntohs(address.sin_port);
        worker = std::thread([this, body] {
            while (!stop) {
                const auto client = accept(listener, nullptr, nullptr);
                if (client == INVALID_SOCKET) break;
                DWORD timeout = 1000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
                char request[8192];
                if (recv(client, request, sizeof(request), 0) > 0) {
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
