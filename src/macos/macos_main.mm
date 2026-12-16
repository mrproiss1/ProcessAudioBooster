#import <Cocoa/Cocoa.h>
#import <CoreAudio/CoreAudio.h>
#if __has_include(<CoreAudio/CATapDescription.h>)
#import <CoreAudio/CATapDescription.h>
#endif
#if __has_include(<CoreAudio/AudioHardwareTaps.h>)
#import <CoreAudio/AudioHardwareTaps.h>
#else
extern "C" {
extern OSStatus AudioHardwareCreateProcessTap(CATapDescription* inDescription, AudioObjectID* outTapID)
    API_AVAILABLE(macos(14.2));
extern OSStatus AudioHardwareDestroyProcessTap(AudioObjectID inTapID)
    API_AVAILABLE(macos(14.2));
}
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const char* kVersion = "1.2.0";
constexpr unsigned short kApiPort = 47891;

inline float SoftClipSample(float x, float gain) {
    if (!std::isfinite(x)) {
        return 0.0f;
    }
    const float y = x * gain;
    constexpr float kThreshold = 0.85f;
    constexpr float kHeadroom = 1.0f - kThreshold;
    const float absY = std::fabs(y);
    if (absY <= kThreshold) {
        return y;
    }
    const float excess = (absY - kThreshold) / kHeadroom;
    const float shaped = kThreshold + kHeadroom * std::tanh(excess);
    return (y < 0.0f) ? -shaped : shaped;
}

std::vector<AudioObjectID> FindSpotifyAudioProcessObjects() {
    std::vector<AudioObjectID> matches;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyProcessObjectList,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };

    UInt32 dataSize = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, nullptr, &dataSize) != noErr ||
        dataSize == 0) {
        return matches;
    }

    std::vector<AudioObjectID> procs(dataSize / sizeof(AudioObjectID));
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &dataSize, procs.data()) != noErr) {
        return matches;
    }

    for (AudioObjectID procId : procs) {
        CFStringRef bundleId = nullptr;
        UInt32 sz = sizeof(bundleId);
        AudioObjectPropertyAddress bidAddr = {
            kAudioProcessPropertyBundleID,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        if (AudioObjectGetPropertyData(procId, &bidAddr, 0, nullptr, &sz, &bundleId) == noErr && bundleId) {
            NSString* nsBid = (__bridge NSString*)bundleId;
            if ([nsBid.lowercaseString containsString:@"spotify"]) {
                matches.push_back(procId);
            }
            CFRelease(bundleId);
        }
    }
    return matches;
}

AudioDeviceID GetDefaultOutputDevice() {
    AudioDeviceID devId = kAudioObjectUnknown;
    UInt32 sz = sizeof(devId);
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &sz, &devId);
    return devId;
}

NSString* GetDeviceUID(AudioDeviceID devId) {
    CFStringRef uid = nullptr;
    UInt32 sz = sizeof(uid);
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyDeviceUID,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(devId, &addr, 0, nullptr, &sz, &uid) == noErr && uid) {
        return (__bridge_transfer NSString*)uid;
    }
    return nil;
}

class MacAudioBooster {
public:
    ~MacAudioBooster() { Stop(); }

    void SetGainPercent(int percent) {
        gainPercent_.store(std::clamp(percent, 0, 1000), std::memory_order_release);
    }

    int GainPercent() const { return gainPercent_.load(std::memory_order_acquire); }

    void SetBoostEnabled(bool enabled) {
        const bool prev = boostEnabled_.exchange(enabled, std::memory_order_acq_rel);
        if (prev == enabled) {
            return;
        }
        if (!enabled) {
            Stop();
        } else {
            PollTarget();
        }
    }

    bool IsBoostEnabled() const { return boostEnabled_.load(std::memory_order_acquire); }
    bool IsAttached() const { return attached_.load(std::memory_order_acquire); }

    bool PollTarget() {
        if (!boostEnabled_.load(std::memory_order_acquire)) {
            if (attached_.load(std::memory_order_acquire)) {
                Stop();
                return true;
            }
            return false;
        }

        const auto spotifyProcs = FindSpotifyAudioProcessObjects();
        const AudioDeviceID currentOut = GetDefaultOutputDevice();

        if (attached_.load(std::memory_order_acquire)) {
            if (spotifyProcs.empty() || currentOut != outputDevId_) {
                Stop();
                if (!spotifyProcs.empty() && currentOut != kAudioObjectUnknown) {
                    StartForProcesses(spotifyProcs, currentOut);
                }
                return true;
            }
            return false;
        }

        if (!spotifyProcs.empty() && currentOut != kAudioObjectUnknown) {
            return StartForProcesses(spotifyProcs, currentOut);
        }
        return false;
    }

    void Stop() {
        if (aggregateDevId_ != kAudioObjectUnknown && ioProcId_ != nullptr) {
            AudioDeviceStop(aggregateDevId_, ioProcId_);
            AudioDeviceDestroyIOProcID(aggregateDevId_, ioProcId_);
            ioProcId_ = nullptr;
        }
        if (aggregateDevId_ != kAudioObjectUnknown) {
            AudioHardwareDestroyAggregateDevice(aggregateDevId_);
            aggregateDevId_ = kAudioObjectUnknown;
        }
        if (tapId_ != kAudioObjectUnknown) {
            if (@available(macOS 14.2, *)) {
                AudioHardwareDestroyProcessTap(tapId_);
            }
            tapId_ = kAudioObjectUnknown;
        }
        outputDevId_ = kAudioObjectUnknown;
        attached_.store(false, std::memory_order_release);
    }

private:
    static OSStatus IOProcCallback(
        AudioDeviceID,
        const AudioTimeStamp*,
        const AudioBufferList* inInputData,
        const AudioTimeStamp*,
        AudioBufferList* outOutputData,
        const AudioTimeStamp*,
        void* clientData) {
        auto* self = static_cast<MacAudioBooster*>(clientData);
        if (!inInputData || !outOutputData || inInputData->mNumberBuffers == 0 || outOutputData->mNumberBuffers == 0) {
            return noErr;
        }

        const float gain = static_cast<float>(self->gainPercent_.load(std::memory_order_relaxed)) / 100.0f;

        // In an Aggregate Device, the Process Tap is appended after any hardware input streams.
        // Inspect the last buffer(s) in inInputData to handle both interleaved stereo (1 buffer, 2 ch)
        // and non-interleaved stereo (2 mono buffers), and map cleanly to either interleaved or
        // non-interleaved output buffers.
        const UInt32 inCount = inInputData->mNumberBuffers;
        const AudioBuffer& lastIn = inInputData->mBuffers[inCount - 1];
        const bool inInterleavedStereo = (lastIn.mNumberChannels >= 2 && lastIn.mData != nullptr);
        const bool inPlanarStereo = (!inInterleavedStereo && inCount >= 2 &&
                                     inInputData->mBuffers[inCount - 2].mData != nullptr &&
                                     lastIn.mData != nullptr);

        UInt32 frames = 0;
        if (inInterleavedStereo) {
            frames = lastIn.mDataByteSize / (sizeof(float) * lastIn.mNumberChannels);
        } else if (inPlanarStereo) {
            frames = std::min(inInputData->mBuffers[inCount - 2].mDataByteSize, lastIn.mDataByteSize) / sizeof(float);
        } else if (lastIn.mData != nullptr) {
            frames = lastIn.mDataByteSize / sizeof(float);
        }
        if (frames == 0) {
            return noErr;
        }

        auto readInSample = [&](UInt32 frame, UInt32 ch) -> float {
            if (inInterleavedStereo) {
                const UInt32 c = std::min(ch, lastIn.mNumberChannels - 1);
                return static_cast<const float*>(lastIn.mData)[frame * lastIn.mNumberChannels + c];
            }
            if (inPlanarStereo) {
                const AudioBuffer& b = (ch == 0) ? inInputData->mBuffers[inCount - 2] : lastIn;
                return static_cast<const float*>(b.mData)[frame];
            }
            return static_cast<const float*>(lastIn.mData)[frame];
        };

        const UInt32 outCount = outOutputData->mNumberBuffers;
        if (outCount == 1 && outOutputData->mBuffers[0].mData != nullptr && outOutputData->mBuffers[0].mNumberChannels >= 2) {
            // Interleaved output
            AudioBuffer& outBuf = outOutputData->mBuffers[0];
            const UInt32 outCh = outBuf.mNumberChannels;
            const UInt32 outFrames = std::min<UInt32>(
                frames,
                static_cast<UInt32>(outBuf.mDataByteSize / (sizeof(float) * outCh)));
            float* dst = static_cast<float*>(outBuf.mData);
            for (UInt32 f = 0; f < outFrames; ++f) {
                float ramp = 1.0f;
                if (self->fadeSamplesDone_ < self->fadeTotalSamples_) {
                    ramp = static_cast<float>(self->fadeSamplesDone_) / static_cast<float>(self->fadeTotalSamples_);
                    ++self->fadeSamplesDone_;
                }
                for (UInt32 c = 0; c < outCh; ++c) {
                    dst[f * outCh + c] = SoftClipSample(readInSample(f, c % 2), gain * ramp);
                }
            }
        } else {
            // Non-interleaved (planar) output
            for (UInt32 f = 0; f < frames; ++f) {
                float ramp = 1.0f;
                if (self->fadeSamplesDone_ < self->fadeTotalSamples_) {
                    ramp = static_cast<float>(self->fadeSamplesDone_) / static_cast<float>(self->fadeTotalSamples_);
                    ++self->fadeSamplesDone_;
                }
                for (UInt32 b = 0; b < outCount; ++b) {
                    AudioBuffer& outBuf = outOutputData->mBuffers[b];
                    if (!outBuf.mData) continue;
                    const UInt32 maxF = outBuf.mDataByteSize / sizeof(float);
                    if (f < maxF) {
                        static_cast<float*>(outBuf.mData)[f] = SoftClipSample(readInSample(f, b % 2), gain * ramp);
                    }
                }
            }
        }
        return noErr;
    }

    bool StartForProcesses(const std::vector<AudioObjectID>& procs, AudioDeviceID outDev) {
        Stop();
        if (@available(macOS 14.2, *)) {
            @autoreleasepool {
                NSString* outUID = GetDeviceUID(outDev);
                if (!outUID) {
                    return false;
                }

                NSMutableArray<NSNumber*>* procNums = [NSMutableArray arrayWithCapacity:procs.size()];
                for (AudioObjectID oid : procs) {
                    [procNums addObject:@(oid)];
                }

                CATapDescription* tapDesc = [[CATapDescription alloc] initStereoMixdownOfProcesses:procNums];
                if (!tapDesc) {
                    return false;
                }
                tapDesc.name = @"ProcessAudioBoosterSpotifyTap";
                tapDesc.privateTap = YES;
                tapDesc.muteBehavior = CATapMuted;

                AudioObjectID newTap = kAudioObjectUnknown;
                if (AudioHardwareCreateProcessTap(tapDesc, &newTap) != noErr || newTap == kAudioObjectUnknown) {
                    return false;
                }
                tapId_ = newTap;

                NSString* tapUUID = tapDesc.UUID.UUIDString;
                NSString* aggUID = [NSString stringWithFormat:@"com.mrproiss1.pab.agg.%@", [[NSUUID UUID] UUIDString]];
                NSDictionary* aggDesc = @{
                    @kAudioAggregateDeviceNameKey : @"ProcessAudioBooster Aggregate",
                    @kAudioAggregateDeviceUIDKey : aggUID,
                    @kAudioAggregateDeviceMainSubDeviceKey : outUID,
                    @kAudioAggregateDeviceIsPrivateKey : @YES,
                    @kAudioAggregateDeviceIsStackedKey : @NO,
                    @kAudioAggregateDeviceTapAutoStartKey : @YES,
                    @kAudioAggregateDeviceSubDeviceListKey : @[
                        @{ @kAudioSubDeviceUIDKey : outUID }
                    ],
                    @kAudioAggregateDeviceTapListKey : @[
                        @{
                            @kAudioSubTapUIDKey : tapUUID,
                            @kAudioSubTapDriftCompensationKey : @YES
                        }
                    ]
                };

                AudioDeviceID newAgg = kAudioObjectUnknown;
                if (AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)aggDesc, &newAgg) != noErr ||
                    newAgg == kAudioObjectUnknown) {
                    Stop();
                    return false;
                }
                aggregateDevId_ = newAgg;
                outputDevId_ = outDev;
                fadeSamplesDone_ = 0;

                if (AudioDeviceCreateIOProcID(aggregateDevId_, &MacAudioBooster::IOProcCallback, this, &ioProcId_) != noErr ||
                    AudioDeviceStart(aggregateDevId_, ioProcId_) != noErr) {
                    Stop();
                    return false;
                }

                attached_.store(true, std::memory_order_release);
                return true;
            }
        }
        return false;
    }

    AudioObjectID tapId_ = kAudioObjectUnknown;
    AudioDeviceID aggregateDevId_ = kAudioObjectUnknown;
    AudioDeviceID outputDevId_ = kAudioObjectUnknown;
    AudioDeviceIOProcID ioProcId_ = nullptr;
    size_t fadeSamplesDone_ = 0;
    size_t fadeTotalSamples_ = 4800;  // ~50ms @ 48kHz stereo

    std::atomic<int> gainPercent_{150};
    std::atomic<bool> boostEnabled_{true};
    std::atomic<bool> attached_{false};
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
            while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t')) ++pos;
            if (text.compare(pos, 4, "true") == 0) { outVal = 1; return true; }
            if (text.compare(pos, 5, "false") == 0) { outVal = 0; return true; }
            char* end = nullptr;
            const long v = std::strtol(text.c_str() + pos, &end, 10);
            if (end != text.c_str() + pos) { outVal = static_cast<int>(v); return true; }
        }
    }
    return false;
}

void SendHttpResponse(int sock, const char* statusLine, const std::string& body) {
    std::string resp;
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
        const ssize_t n = send(sock, resp.data() + sent, resp.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

}  // namespace

@interface AppDelegate : NSObject <NSApplicationDelegate>
@property (strong) NSStatusItem* statusItem;
@property (strong) NSMenuItem* statusMenuItem;
@property (strong) NSMenuItem* toggleMenuItem;
@property (strong) NSTimer* pollTimer;
@end

@implementation AppDelegate {
    MacAudioBooster _booster;
    std::atomic<bool> _serverRunning;
    std::atomic<int> _listenSock;
    std::thread _serverThread;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    NSUserDefaults* defs = [NSUserDefaults standardUserDefaults];
    if ([defs objectForKey:@"GainPercent"]) {
        _booster.SetGainPercent((int)[defs integerForKey:@"GainPercent"]);
    }
    if ([defs objectForKey:@"BoostEnabled"]) {
        _booster.SetBoostEnabled([defs boolForKey:@"BoostEnabled"]);
    }

    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.title = [NSString stringWithFormat:@"%d%%", _booster.GainPercent()];

    NSMenu* menu = [[NSMenu alloc] init];
    self.statusMenuItem = [[NSMenuItem alloc] initWithTitle:@"Spotify: Waiting..." action:nil keyEquivalent:@""];
    [menu addItem:self.statusMenuItem];
    [menu addItem:[NSMenuItem separatorItem]];

    self.toggleMenuItem = [[NSMenuItem alloc] initWithTitle:@"Enable Spotify Boost"
                                                     action:@selector(toggleBoost:)
                                              keyEquivalent:@""];
    self.toggleMenuItem.target = self;
    self.toggleMenuItem.state = _booster.IsBoostEnabled() ? NSControlStateValueOn : NSControlStateValueOff;
    [menu addItem:self.toggleMenuItem];

    for (NSNumber* preset in @[@100, @150, @200, @300, @500, @1000]) {
        NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"Set Boost: %@%%", preset]
                                                      action:@selector(selectPreset:)
                                               keyEquivalent:@""];
        item.target = self;
        item.tag = preset.integerValue;
        [menu addItem:item];
    }

    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem* quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
    [menu addItem:quitItem];
    self.statusItem.menu = menu;

    _booster.PollTarget();
    [self syncMenuUI];
    [self startHttpServer];

    self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                      target:self
                                                    selector:@selector(onPollTimer:)
                                                    userInfo:nil
                                                     repeats:YES];
}

- (void)applicationWillTerminate:(NSNotification*)notification {
    (void)notification;
    [self.pollTimer invalidate];
    _serverRunning.store(false, std::memory_order_release);
    int ls = _listenSock.exchange(-1, std::memory_order_acq_rel);
    if (ls >= 0) {
        shutdown(ls, SHUT_RDWR);
        close(ls);
    }
    if (_serverThread.joinable()) {
        _serverThread.join();
    }
    _booster.Stop();
}

- (void)onPollTimer:(NSTimer*)timer {
    (void)timer;
    if (_booster.PollTarget()) {
        [self syncMenuUI];
    }
}

- (void)toggleBoost:(id)sender {
    (void)sender;
    const bool next = !_booster.IsBoostEnabled();
    _booster.SetBoostEnabled(next);
    [[NSUserDefaults standardUserDefaults] setBool:next forKey:@"BoostEnabled"];
    [self syncMenuUI];
}

- (void)selectPreset:(NSMenuItem*)sender {
    const int val = (int)sender.tag;
    _booster.SetGainPercent(val);
    [[NSUserDefaults standardUserDefaults] setInteger:val forKey:@"GainPercent"];
    [self syncMenuUI];
}

- (void)syncMenuUI {
    const int gain = _booster.GainPercent();
    const bool enabled = _booster.IsBoostEnabled();
    const bool attached = _booster.IsAttached();
    self.statusItem.button.title = enabled ? [NSString stringWithFormat:@"%d%%", gain] : @"Off";
    self.toggleMenuItem.state = enabled ? NSControlStateValueOn : NSControlStateValueOff;
    if (!enabled) {
        self.statusMenuItem.title = @"Spotify: Bypassed";
    } else if (attached) {
        self.statusMenuItem.title = [NSString stringWithFormat:@"Spotify: Active (%d%%)", gain];
    } else {
        self.statusMenuItem.title = [NSString stringWithFormat:@"Spotify: Waiting (%d%%)", gain];
    }
}

- (std::string)statusJson {
    char buf[160]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "{\"gain\":%d,\"enabled\":%s,\"attached\":%s,\"version\":\"%s\"}",
        _booster.GainPercent(),
        _booster.IsBoostEnabled() ? "true" : "false",
        _booster.IsAttached() ? "true" : "false",
        kVersion);
    return std::string(buf);
}

- (void)startHttpServer {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return;
    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kApiPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(s, 8) < 0) {
        close(s);
        return;
    }
    _listenSock.store(s, std::memory_order_release);
    _serverRunning.store(true, std::memory_order_release);

    _serverThread = std::thread([self]() {
        while (self->_serverRunning.load(std::memory_order_acquire)) {
            int ls = self->_listenSock.load(std::memory_order_acquire);
            if (ls < 0) break;
            int client = accept(ls, nullptr, nullptr);
            if (client < 0) continue;

            timeval tv{};
            tv.tv_sec = 2;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

            char buf[4096]{};
            ssize_t n = recv(client, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                std::string req(buf, static_cast<size_t>(n));
                size_t lineEnd = req.find("\r\n");
                std::string line = (lineEnd != std::string::npos) ? req.substr(0, lineEnd) : req;
                size_t sp1 = line.find(' ');
                if (sp1 != std::string::npos) {
                    std::string method = line.substr(0, sp1);
                    size_t sp2 = line.find(' ', sp1 + 1);
                    std::string target = (sp2 != std::string::npos) ? line.substr(sp1 + 1, sp2 - sp1 - 1) : "/";
                    if (method == "OPTIONS") {
                        SendHttpResponse(client, "204 No Content", "");
                    } else {
                        size_t qPos = target.find('?');
                        std::string path = (qPos != std::string::npos) ? target.substr(0, qPos) : target;
                        std::string query = (qPos != std::string::npos) ? target.substr(qPos + 1) : "";
                        size_t bPos = req.find("\r\n\r\n");
                        std::string body = (bPos != std::string::npos) ? req.substr(bPos + 4) : "";
                        std::string params = query + "\n" + body;

                        if (method == "GET" && (path == "/status" || path == "/")) {
                            SendHttpResponse(client, "200 OK", [self statusJson]);
                        } else if (method == "POST" && path == "/gain") {
                            int val = 100;
                            if (ParseIntParam(params, "value", val) || ParseIntParam(params, "gain", val)) {
                                val = std::clamp(val, 0, 1000);
                                self->_booster.SetGainPercent(val);
                                dispatch_async(dispatch_get_main_queue(), ^{
                                    [[NSUserDefaults standardUserDefaults] setInteger:val forKey:@"GainPercent"];
                                    [self syncMenuUI];
                                });
                                SendHttpResponse(client, "200 OK", [self statusJson]);
                            } else {
                                SendHttpResponse(client, "400 Bad Request", "{\"error\":\"missing gain\"}");
                            }
                        } else if (method == "POST" && path == "/enabled") {
                            int val = 1;
                            if (ParseIntParam(params, "value", val) || ParseIntParam(params, "enabled", val)) {
                                bool en = (val != 0);
                                dispatch_async(dispatch_get_main_queue(), ^{
                                    self->_booster.SetBoostEnabled(en);
                                    [[NSUserDefaults standardUserDefaults] setBool:en forKey:@"BoostEnabled"];
                                    [self syncMenuUI];
                                });
                                char respBuf[160]{};
                                std::snprintf(respBuf, sizeof(respBuf),
                                              "{\"gain\":%d,\"enabled\":%s,\"attached\":%s,\"version\":\"%s\"}",
                                              self->_booster.GainPercent(),
                                              en ? "true" : "false",
                                              self->_booster.IsAttached() ? "true" : "false",
                                              kVersion);
                                SendHttpResponse(client, "200 OK", respBuf);
                            } else {
                                SendHttpResponse(client, "400 Bad Request", "{\"error\":\"missing enabled\"}");
                            }
                        } else {
                            SendHttpResponse(client, "404 Not Found", "{\"error\":\"not found\"}");
                        }
                    }
                }
            }
            close(client);
        }
    });
}

@end

int main(int argc, const char* argv[]) {
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSApplication* app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        AppDelegate* delegate = [[AppDelegate alloc] init];
        [app setDelegate:delegate];
        [app run];
    }
    return 0;
}
