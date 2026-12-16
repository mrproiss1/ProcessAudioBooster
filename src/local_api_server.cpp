#include "local_api_server.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

bool ParseIntParam(const std::string& text, const char* key, int& outVal) {
    const std::string needle = std::string(key) + "=";
    size_t pos = text.find(needle);
    if (pos != std::string::npos) {
        pos += needle.size();
        char* end = nullptr;
        const long v = std::strtol(text.c_str() + pos, &end, 10);
        if (end != text.c_str() + pos) {
            outVal = static_cast<int>(v);
            return true;
        }
    }

    const std::string jsonNeedle = "\"" + std::string(key) + "\"";
    pos = text.find(jsonNeedle);
    if (pos != std::string::npos) {
        pos = text.find(':', pos + jsonNeedle.size());
        if (pos != std::string::npos) {
            ++pos;
            while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) {
                ++pos;
            }
            if (text.compare(pos, 4, "true") == 0) {
                outVal = 1;
                return true;
            }
            if (text.compare(pos, 5, "false") == 0) {
                outVal = 0;
                return true;
            }
            char* end = nullptr;
            const long v = std::strtol(text.c_str() + pos, &end, 10);
            if (end != text.c_str() + pos) {
                outVal = static_cast<int>(v);
                return true;
            }
        }
    }
    return false;
}

std::string BuildStatusJson(const BoosterStatusSnapshot& s) {
    char buf[160]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "{\"gain\":%d,\"enabled\":%s,\"attached\":%s,\"version\":\"1.1.0\"}",
        s.gainPercent,
        s.boostEnabled ? "true" : "false",
        s.attached ? "true" : "false");
    return std::string(buf);
}

void SendHttpResponse(SOCKET sock, const char* statusLine, const std::string& body) {
    std::string resp;
    resp.reserve(256 + body.size());
    resp += "HTTP/1.1 ";
    resp += statusLine;
    resp += "\r\n";
    resp += "Content-Type: application/json\r\n";
    resp += "Access-Control-Allow-Origin: *\r\n";
    resp += "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
    resp += "Access-Control-Allow-Headers: Content-Type\r\n";
    resp += "Access-Control-Allow-Private-Network: true\r\n";
    resp += "Cache-Control: no-store\r\n";
    resp += "Connection: close\r\n";
    resp += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    resp += body;

    size_t sent = 0;
    while (sent < resp.size()) {
        const int n = send(sock, resp.data() + sent, static_cast<int>(resp.size() - sent), 0);
        if (n <= 0) {
            break;
        }
        sent += static_cast<size_t>(n);
    }
}

}  // namespace

LocalApiServer::~LocalApiServer() {
    Stop();
}

bool LocalApiServer::Start(unsigned short port, StatusFn getStatus, SetGainFn setGain, SetEnabledFn setEnabled) {
    Stop();
    port_ = port;
    getStatus_ = std::move(getStatus);
    setGain_ = std::move(setGain);
    setEnabled_ = std::move(setEnabled);

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return false;
    }

    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR || listen(s, 8) == SOCKET_ERROR) {
        closesocket(s);
        WSACleanup();
        return false;
    }

    listenSock_.store(static_cast<uintptr_t>(s), std::memory_order_release);
    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&LocalApiServer::ServerThreadMain, this);
    return true;
}

void LocalApiServer::Stop() {
    const bool wasRunning = running_.exchange(false, std::memory_order_acq_rel);
    const uintptr_t raw = listenSock_.exchange(static_cast<uintptr_t>(INVALID_SOCKET), std::memory_order_acq_rel);
    if (raw != static_cast<uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(raw));
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (wasRunning) {
        WSACleanup();
    }
}

void LocalApiServer::ServerThreadMain() {
    while (running_.load(std::memory_order_acquire)) {
        const SOCKET ls = static_cast<SOCKET>(listenSock_.load(std::memory_order_acquire));
        if (ls == INVALID_SOCKET) {
            break;
        }
        SOCKET client = accept(ls, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }
        HandleClient(static_cast<uintptr_t>(client));
        closesocket(client);
    }
}

void LocalApiServer::HandleClient(uintptr_t clientSock) {
    SOCKET sock = static_cast<SOCKET>(clientSock);
    DWORD timeoutMs = 1500;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    char buf[4096]{};
    const int received = recv(sock, buf, sizeof(buf) - 1, 0);
    if (received <= 0) {
        return;
    }
    std::string req(buf, static_cast<size_t>(received));

    const size_t lineEnd = req.find("\r\n");
    const std::string requestLine = (lineEnd != std::string::npos) ? req.substr(0, lineEnd) : req;

    const size_t sp1 = requestLine.find(' ');
    if (sp1 == std::string::npos) {
        SendHttpResponse(sock, "400 Bad Request", "{\"error\":\"bad request\"}");
        return;
    }
    const std::string method = requestLine.substr(0, sp1);
    const size_t sp2 = requestLine.find(' ', sp1 + 1);
    const std::string target = (sp2 != std::string::npos) ? requestLine.substr(sp1 + 1, sp2 - sp1 - 1) : "/";

    if (method == "OPTIONS") {
        SendHttpResponse(sock, "204 No Content", "");
        return;
    }

    const size_t qPos = target.find('?');
    const std::string path = (qPos != std::string::npos) ? target.substr(0, qPos) : target;
    const std::string query = (qPos != std::string::npos) ? target.substr(qPos + 1) : "";

    const size_t bodyPos = req.find("\r\n\r\n");
    const std::string body = (bodyPos != std::string::npos) ? req.substr(bodyPos + 4) : "";
    const std::string params = query + "\n" + body;

    if (method == "GET" && (path == "/status" || path == "/")) {
        const BoosterStatusSnapshot snap = getStatus_ ? getStatus_() : BoosterStatusSnapshot{};
        SendHttpResponse(sock, "200 OK", BuildStatusJson(snap));
        return;
    }

    if (method == "POST" && path == "/gain") {
        int val = 100;
        if (!ParseIntParam(params, "value", val) && !ParseIntParam(params, "gain", val)) {
            SendHttpResponse(sock, "400 Bad Request", "{\"error\":\"missing gain\"}");
            return;
        }
        val = std::clamp(val, 0, 1000);
        if (setGain_) {
            setGain_(val);
        }
        BoosterStatusSnapshot snap = getStatus_ ? getStatus_() : BoosterStatusSnapshot{};
        snap.gainPercent = val;
        SendHttpResponse(sock, "200 OK", BuildStatusJson(snap));
        return;
    }

    if (method == "POST" && path == "/enabled") {
        int val = 1;
        if (!ParseIntParam(params, "value", val) && !ParseIntParam(params, "enabled", val)) {
            SendHttpResponse(sock, "400 Bad Request", "{\"error\":\"missing enabled\"}");
            return;
        }
        const bool enabled = (val != 0);
        if (setEnabled_) {
            setEnabled_(enabled);
        }
        BoosterStatusSnapshot snap = getStatus_ ? getStatus_() : BoosterStatusSnapshot{};
        snap.boostEnabled = enabled;
        SendHttpResponse(sock, "200 OK", BuildStatusJson(snap));
        return;
    }

    SendHttpResponse(sock, "404 Not Found", "{\"error\":\"not found\"}");
}
