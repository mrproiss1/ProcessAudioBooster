#include <arpa/inet.h>
#include <netinet/in.h>
#include <pulse/pulseaudio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kVersion = "1.2.0";
constexpr unsigned short kApiPort = 47891;

std::atomic<bool> gRunning{true};
std::atomic<int> gGainPercent{150};
std::atomic<bool> gBoostEnabled{true};
std::atomic<bool> gAttached{false};
std::atomic<int> gListenSock{-1};

void HandleSignal(int) {
    gRunning.store(false, std::memory_order_release);
    const int s = gListenSock.exchange(-1, std::memory_order_acq_rel);
    if (s >= 0) {
        shutdown(s, SHUT_RDWR);
        close(s);
    }
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

fs::path GetConfigPath() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    fs::path base;
    if (xdg && xdg[0] != '\0') {
        base = fs::path(xdg);
    } else {
        const char* home = std::getenv("HOME");
        base = home ? (fs::path(home) / ".config") : fs::path("/tmp");
    }
    return base / "process-audio-booster" / "config.ini";
}

void LoadConfig() {
    std::ifstream in(GetConfigPath());
    if (!in) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("GainPercent=", 0) == 0) {
            const int v = std::atoi(line.c_str() + 12);
            gGainPercent.store(std::clamp(v, 0, 1000), std::memory_order_release);
        } else if (line.rfind("BoostEnabled=", 0) == 0) {
            const int v = std::atoi(line.c_str() + 13);
            gBoostEnabled.store(v != 0, std::memory_order_release);
        }
    }
}

void SaveConfig() {
    const fs::path p = GetConfigPath();
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::trunc);
    if (!out) {
        return;
    }
    out << "GainPercent=" << gGainPercent.load(std::memory_order_acquire) << "\n";
    out << "BoostEnabled=" << (gBoostEnabled.load(std::memory_order_acquire) ? 1 : 0) << "\n";
}

bool IsSpotifySinkInput(const pa_sink_input_info* info) {
    if (!info || !info->proplist) {
        return false;
    }
    const char* binary = pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_PROCESS_BINARY);
    if (binary && ToLower(binary).find("spotify") != std::string::npos) {
        return true;
    }
    const char* appName = pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_NAME);
    if (appName && ToLower(appName).find("spotify") != std::string::npos) {
        return true;
    }
    if (info->name && ToLower(info->name).find("spotify") != std::string::npos) {
        return true;
    }
    return false;
}

class PulseBooster {
public:
    bool Start() {
        mainloop_ = pa_threaded_mainloop_new();
        if (!mainloop_) {
            return false;
        }
        pa_mainloop_api* api = pa_threaded_mainloop_get_api(mainloop_);
        context_ = pa_context_new(api, "ProcessAudioBooster");
        if (!context_) {
            pa_threaded_mainloop_free(mainloop_);
            mainloop_ = nullptr;
            return false;
        }

        pa_context_set_state_callback(context_, &PulseBooster::OnContextState, this);
        pa_context_set_subscribe_callback(context_, &PulseBooster::OnSubscribeEvent, this);

        pa_threaded_mainloop_lock(mainloop_);
        if (pa_context_connect(context_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
            pa_threaded_mainloop_unlock(mainloop_);
            Stop();
            return false;
        }
        if (pa_threaded_mainloop_start(mainloop_) < 0) {
            pa_threaded_mainloop_unlock(mainloop_);
            Stop();
            return false;
        }

        while (!ready_ && !failed_ && gRunning.load(std::memory_order_acquire)) {
            pa_threaded_mainloop_wait(mainloop_);
        }

        if (ready_) {
            pa_operation* op = pa_context_subscribe(context_, PA_SUBSCRIPTION_MASK_SINK_INPUT, nullptr, nullptr);
            if (op) {
                pa_operation_unref(op);
            }
            ApplyToSpotifyLocked(false);
        }
        pa_threaded_mainloop_unlock(mainloop_);
        return ready_;
    }

    void ApplyCurrentGain() {
        if (!mainloop_ || !context_) {
            return;
        }
        pa_threaded_mainloop_lock(mainloop_);
        if (ready_) {
            ApplyToSpotifyLocked(false);
        }
        pa_threaded_mainloop_unlock(mainloop_);
    }

    void RestoreSpotifyVolume() {
        if (!mainloop_ || !context_) {
            return;
        }
        pa_threaded_mainloop_lock(mainloop_);
        if (ready_) {
            ApplyToSpotifyLocked(true);
            // Brief drain so volume reset reaches server before disconnect.
            pa_threaded_mainloop_unlock(mainloop_);
            usleep(60000);
            return;
        }
        pa_threaded_mainloop_unlock(mainloop_);
    }

    void Stop() {
        if (mainloop_) {
            RestoreSpotifyVolume();
            pa_threaded_mainloop_stop(mainloop_);
        }
        if (context_) {
            pa_context_disconnect(context_);
            pa_context_unref(context_);
            context_ = nullptr;
        }
        if (mainloop_) {
            pa_threaded_mainloop_free(mainloop_);
            mainloop_ = nullptr;
        }
        ready_ = false;
        gAttached.store(false, std::memory_order_release);
    }

private:
    struct ApplyCtx {
        PulseBooster* self = nullptr;
        bool forceNormal = false;
        bool foundAny = false;
    };

    static void OnContextState(pa_context* ctx, void* userdata) {
        auto* self = static_cast<PulseBooster*>(userdata);
        const pa_context_state_t state = pa_context_get_state(ctx);
        if (state == PA_CONTEXT_READY) {
            self->ready_ = true;
            pa_threaded_mainloop_signal(self->mainloop_, 0);
        } else if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
            self->failed_ = true;
            pa_threaded_mainloop_signal(self->mainloop_, 0);
        }
    }

    static void OnSubscribeEvent(pa_context*, pa_subscription_event_type_t type, uint32_t, void* userdata) {
        auto* self = static_cast<PulseBooster*>(userdata);
        const auto facility = type & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
        const auto op = type & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
        if (facility == PA_SUBSCRIPTION_EVENT_SINK_INPUT &&
            (op == PA_SUBSCRIPTION_EVENT_NEW || op == PA_SUBSCRIPTION_EVENT_REMOVE)) {
            self->ApplyToSpotifyLocked(false);
        }
    }

    static void OnSinkInputInfo(pa_context* ctx, const pa_sink_input_info* info, int eol, void* userdata) {
        auto* actx = static_cast<ApplyCtx*>(userdata);
        if (eol > 0 || !info) {
            gAttached.store(actx->foundAny && !actx->forceNormal && gBoostEnabled.load(std::memory_order_acquire),
                            std::memory_order_release);
            delete actx;
            return;
        }

        if (!IsSpotifySinkInput(info)) {
            return;
        }

        actx->foundAny = true;
        const int percent = (actx->forceNormal || !gBoostEnabled.load(std::memory_order_acquire))
                                ? 100
                                : gGainPercent.load(std::memory_order_acquire);

        // PulseAudio/PipeWire linear scale: pa_sw_volume_from_linear(1.0) == PA_VOLUME_NORM.
        const double linear = static_cast<double>(std::clamp(percent, 0, 1000)) / 100.0;
        pa_volume_t targetVol = pa_sw_volume_from_linear(linear);
        if (targetVol > PA_VOLUME_MAX) {
            targetVol = PA_VOLUME_MAX;
        }

        pa_cvolume cvol = info->volume;
        pa_cvolume_set(&cvol, cvol.channels, targetVol);
        pa_operation* op = pa_context_set_sink_input_volume(ctx, info->index, &cvol, nullptr, nullptr);
        if (op) {
            pa_operation_unref(op);
        }
    }

    void ApplyToSpotifyLocked(bool forceNormal) {
        auto* actx = new ApplyCtx{this, forceNormal, false};
        pa_operation* op = pa_context_get_sink_input_info_list(context_, &PulseBooster::OnSinkInputInfo, actx);
        if (op) {
            pa_operation_unref(op);
        } else {
            delete actx;
        }
    }

    pa_threaded_mainloop* mainloop_ = nullptr;
    pa_context* context_ = nullptr;
    bool ready_ = false;
    bool failed_ = false;
};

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

std::string BuildStatusJson() {
    char buf[160]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "{\"gain\":%d,\"enabled\":%s,\"attached\":%s,\"version\":\"%s\"}",
        gGainPercent.load(std::memory_order_acquire),
        gBoostEnabled.load(std::memory_order_acquire) ? "true" : "false",
        gAttached.load(std::memory_order_acquire) ? "true" : "false",
        kVersion);
    return std::string(buf);
}

void SendHttpResponse(int sock, const char* statusLine, const std::string& body) {
    std::string resp;
    resp.reserve(256 + body.size());
    resp += "HTTP/1.1 ";
    resp += statusLine;
    resp += "\r\nContent-Type: application/json\r\n";
    resp += "Access-Control-Allow-Origin: *\r\n";
    resp += "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
    resp += "Access-Control-Allow-Headers: Content-Type\r\n";
    resp += "Access-Control-Allow-Private-Network: true\r\n";
    resp += "Cache-Control: no-store\r\nConnection: close\r\n";
    resp += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    resp += body;

    size_t sent = 0;
    while (sent < resp.size()) {
        const ssize_t n = send(sock, resp.data() + sent, resp.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            break;
        }
        sent += static_cast<size_t>(n);
    }
}

void HandleHttpClient(int sock, PulseBooster& booster) {
    timeval tv{};
    tv.tv_sec = 2;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char buf[4096]{};
    const ssize_t received = recv(sock, buf, sizeof(buf) - 1, 0);
    if (received <= 0) {
        return;
    }
    const std::string req(buf, static_cast<size_t>(received));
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
        booster.ApplyCurrentGain();
        SendHttpResponse(sock, "200 OK", BuildStatusJson());
        return;
    }

    if (method == "POST" && path == "/gain") {
        int val = 100;
        if (!ParseIntParam(params, "value", val) && !ParseIntParam(params, "gain", val)) {
            SendHttpResponse(sock, "400 Bad Request", "{\"error\":\"missing gain\"}");
            return;
        }
        gGainPercent.store(std::clamp(val, 0, 1000), std::memory_order_release);
        SaveConfig();
        booster.ApplyCurrentGain();
        SendHttpResponse(sock, "200 OK", BuildStatusJson());
        return;
    }

    if (method == "POST" && path == "/enabled") {
        int val = 1;
        if (!ParseIntParam(params, "value", val) && !ParseIntParam(params, "enabled", val)) {
            SendHttpResponse(sock, "400 Bad Request", "{\"error\":\"missing enabled\"}");
            return;
        }
        gBoostEnabled.store(val != 0, std::memory_order_release);
        SaveConfig();
        booster.ApplyCurrentGain();
        SendHttpResponse(sock, "200 OK", BuildStatusJson());
        return;
    }

    SendHttpResponse(sock, "404 Not Found", "{\"error\":\"not found\"}");
}

}  // namespace

int main() {
    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    LoadConfig();

    PulseBooster booster;
    if (!booster.Start()) {
        std::fprintf(stderr, "ProcessAudioBooster: failed to connect to PulseAudio / PipeWire-Pulse.\n");
        return 1;
    }

    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        booster.Stop();
        return 1;
    }

    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kApiPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(s, 8) < 0) {
        std::fprintf(stderr, "ProcessAudioBooster: port %u already in use.\n", kApiPort);
        close(s);
        booster.Stop();
        return 0;
    }

    gListenSock.store(s, std::memory_order_release);
    std::printf("ProcessAudioBooster %s (Linux PipeWire/PulseAudio) listening on 127.0.0.1:%u\n", kVersion, kApiPort);
    std::fflush(stdout);

    while (gRunning.load(std::memory_order_acquire)) {
        const int ls = gListenSock.load(std::memory_order_acquire);
        if (ls < 0) {
            break;
        }
        const int client = accept(ls, nullptr, nullptr);
        if (client < 0) {
            if (!gRunning.load(std::memory_order_acquire)) {
                break;
            }
            continue;
        }
        HandleHttpClient(client, booster);
        close(client);
    }

    const int ls = gListenSock.exchange(-1, std::memory_order_acq_rel);
    if (ls >= 0) {
        close(ls);
    }
    booster.Stop();
    return 0;
}
