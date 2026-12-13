#include "music_controller.h"

#include <algorithm>
#include <cstring>
#include <string_view>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_pthread.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"
#include "audio_codec.h"
#include "audio_service.h"
#include "board.h"
#include "http.h"
#include "settings.h"

static const char* TAG = "MusicController";

namespace {

std::string UrlEncode(const std::string& str) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : str) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

// Size of an ID3v2 tag at the start of the buffer, or 0 if absent / incomplete.
size_t Id3TagSize(const uint8_t* data, size_t size) {
    if (size < 10 || std::memcmp(data, "ID3", 3) != 0) {
        return 0;
    }
    uint32_t tag = (static_cast<uint32_t>(data[6] & 0x7F) << 21) |
                   (static_cast<uint32_t>(data[7] & 0x7F) << 14) |
                   (static_cast<uint32_t>(data[8] & 0x7F) << 7) |
                   (static_cast<uint32_t>(data[9] & 0x7F));
    size_t total = 10 + tag;
    return total <= size ? total : 0;  // wait for the whole header before skipping
}

// Lowercase ASCII and drop separators so station names match regardless of spacing/case.
// Cyrillic bytes are kept verbatim (ASR/TTS output is already lowercase in practice).
std::string Normalize(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '.' || c == ',' || c == '!') {
            continue;
        }
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<unsigned char>(c + 32);
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

// Device-owned station table. The voice agent only supplies a NAME; the firmware maps it to a
// known-good direct MP3 stream. This is deliberate: the model reliably lists station names from
// the knowledge base but HALLUCINATES stream URLs (e.g. a dead stream.zeno.fm link), which caused
// both "music does not play" and (with no HTTP timeout) a multi-minute freeze in `speaking`.
// Every URL below was verified to return `200` + `audio/mpeg` as a direct (non-redirecting) stream.
struct Station {
    const char* url;
    std::vector<std::string> aliases;  // normalized (no spaces, lowercase)
};

const std::vector<Station>& Stations() {
    static const std::vector<Station> kStations = {
        {"https://icast.connectmedia.hu/5001/live.mp3", {"ретро", "retro", "retroradio"}},
        {"https://media-ssl.musicradio.com/Heart80sMP3", {"харт", "heart80s", "heart", "харт80s"}},
        {"http://100radio-80.ice.infomaniak.ch/100radio-80-128.mp3",
         {"стопроцентов", "процентов", "процент", "100процентов", "100percent", "сто"}},
        {"https://cast1.torontocast.com:4610/stream",
         {"классикрок", "классик", "рок", "classicrock", "classicrock"}},
        {"http://c2.auracast.net:8048/stream",
         {"тысячахитов", "хитов", "тысяча", "1000hits", "хит"}},
        {"https://ice1.somafm.com/groovesalad-128-mp3",
         {"спокойно", "спокойн", "лаунж", "groovesalad", "chill", "chillout"}},
        {"http://17573.live.streamtheworld.com:3690/977_80_SC", {"977"}},
        {"https://s1-webradio.oldie-antenne.de/oldie-antenne", {"олди", "oldie", "oldieantenne"}},
    };
    return kStations;
}

// Resolve a station name to its URL by normalized substring match. Empty if unknown.
std::string ResolveStationUrl(const std::string& name) {
    const std::string q = Normalize(name);
    if (q.empty()) {
        return {};
    }
    for (const auto& st : Stations()) {
        for (const auto& a : st.aliases) {
            if (q.find(a) != std::string::npos) {
                return st.url;
            }
        }
    }
    return {};
}

// Only honor a raw `uri` if its host is one we know serves a direct MP3 stream. This prevents a
// fabricated URL from reaching http->Open() (and hanging / failing) when the model misbehaves.
bool HostAllowed(const std::string& url) {
    static const char* kHosts[] = {
        "icast.connectmedia.hu", "media-ssl.musicradio.com", "100radio-80.ice.infomaniak.ch",
        "cast1.torontocast.com", "c2.auracast.net", "ice1.somafm.com",
        "17573.live.streamtheworld.com", "s1-webradio.oldie-antenne.de",
        "bigrradio.cdnstream1.com", "hydra.cdnstream.com", "regiocast.streamabc.net",
        "cast1.torontocast.com",
    };
    for (const char* h : kHosts) {
        if (url.find(h) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Bounded HTTP time. Streaming radio delivers data continuously, so a generous read timeout still
// fails a dead/unreachable host quickly instead of blocking for minutes (the old freeze).
constexpr int kStreamTimeoutMs = 12000;
constexpr int kSearchTimeoutMs = 8000;

}  // namespace

MusicController::~MusicController() {
    Stop();
    if (worker_.joinable()) {
        worker_.join();
    }
    TeardownDecoder();
}

void MusicController::Initialize() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.music.play",
        "Play a radio/music station on the robot. Pass `song` = the station NAME the user asked "
        "for (known stations: ретро, харт/heart, сто процентов, классик рок, тысяча хитов, "
        "спокойно, 977, олди). The device maps the name to a working stream ITSELF — do NOT invent "
        "or pass a stream URL. Only set `uri` for an exact direct MP3/stream URL the user dictated. "
        "Music plays exclusively: assistant speech pauses it while the device is listening/speaking.",
        PropertyList({
            Property("uri", kPropertyTypeString, std::string("")),
            Property("song", kPropertyTypeString, std::string("")),
            Property("artist", kPropertyTypeString, std::string("")),
        }),
        [this](const PropertyList& props) -> ToolResult {
            const auto& uri = props["uri"].value<std::string>();
            const auto& song = props["song"].value<std::string>();
            const auto& artist = props["artist"].value<std::string>();

            // Prefer resolving a station by name (device-owned table). Fall back to a raw uri only
            // when it is an allowed host, so a hallucinated URL is never handed to http->Open().
            std::string url = ResolveStationUrl(song);
            if (url.empty()) {
                url = ResolveStationUrl(uri);
            }
            if (url.empty() && HostAllowed(uri)) {
                url = uri;
            }
            if (url.empty()) {
                if (!song.empty()) {
                    // Unknown name: last resort is a configured external search API (usually off).
                    if (PlayNamed(song, artist)) {
                        return true;
                    }
                    return std::unexpected(
                        "station not in built-in list (try: ретро, харт, сто процентов, классик "
                        "рок, тысяча хитов, спокойно, 977, олди)");
                }
                return std::unexpected(
                    "music.play needs a known station name in `song`, or an allowed direct MP3 `uri`");
            }
            if (!PlayUri(url)) {
                return std::unexpected("failed to start music playback");
            }
            return true;
        });

    mcp.AddTool("self.music.stop", "Stop music playback on the robot.", PropertyList(),
                [this](const PropertyList&) -> ToolResult {
                    Stop();
                    return true;
                });

    mcp.AddTool("self.music.get_state",
                "Get music player state as JSON: {state, playing, position_ms, source}.",
                PropertyList(), [this](const PropertyList&) -> ToolResult {
                    cJSON* root = cJSON_CreateObject();
                    const State st = state_.load();
                    const char* name = st == State::kPlaying ? "playing"
                                       : st == State::kPaused ? "paused"
                                                              : "idle";
                    cJSON_AddStringToObject(root, "state", name);
                    cJSON_AddBoolToObject(root, "playing", st == State::kPlaying);
                    cJSON_AddNumberToObject(root, "position_ms", position_ms_.load());
                    cJSON_AddStringToObject(root, "source", current_source_.c_str());
                    char* json = cJSON_PrintUnformatted(root);
                    std::string out = json != nullptr ? json : "{}";
                    if (json != nullptr) {
                        cJSON_free(json);
                    }
                    cJSON_Delete(root);
                    return out;
                });

    ESP_LOGI(TAG, "MusicController tools registered");
}

bool MusicController::PlayUri(const std::string& uri) {
    if (uri.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(ctrl_mutex_);

    // Stop any current stream and wait for its worker to exit before starting a new one.
    stop_requested_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }

    position_ms_.store(0);
    current_source_ = uri;
    stop_requested_.store(false);
    state_.store(State::kPlaying);

    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 8192;
    cfg.prio = 5;
    cfg.thread_name = "music_play";
    esp_pthread_set_cfg(&cfg);

    worker_ = std::thread([this, uri]() { WorkerLoop(uri); });
    return true;
}

bool MusicController::PlayNamed(const std::string& song, const std::string& artist) {
    Settings settings("music");
    std::string api_base = settings.GetString("api_base", "");
    if (api_base.empty()) {
        ESP_LOGW(TAG, "music.api_base is not configured; cannot resolve '%s'", song.c_str());
        return false;
    }
    std::string url = api_base + "/stream_pcm?song=" + UrlEncode(song);
    if (!artist.empty()) {
        url += "&artist=" + UrlEncode(artist);
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(kSearchTimeoutMs);
    http->SetHeader("User-Agent", "PinkieBot/1.0");
    http->SetHeader("Accept", "application/json");
    if (auto opened = http->Open("GET", url); !opened) {
        ESP_LOGE(TAG, "music search: failed to open %s", url.c_str());
        return false;
    }
    auto status = http->GetStatusCode();
    std::string body = http->ReadAll();
    http->Close();
    if (!status || *status != 200) {
        ESP_LOGE(TAG, "music search: HTTP %d", status ? *status : -1);
        return false;
    }

    cJSON* resp = cJSON_Parse(body.c_str());
    std::string audio_url;
    if (resp != nullptr) {
        cJSON* item = cJSON_GetObjectItem(resp, "audio_url");
        if (cJSON_IsString(item) && item->valuestring != nullptr) {
            audio_url = item->valuestring;
        }
        cJSON_Delete(resp);
    }
    if (audio_url.empty()) {
        ESP_LOGW(TAG, "music search: no audio_url for '%s'", song.c_str());
        return false;
    }
    return PlayUri(audio_url);
}

void MusicController::Stop() {
    stop_requested_.store(true);
    state_.store(State::kIdle);
    // Wake the worker if it is blocked on a full playback queue / HTTP read by leaving it to
    // observe the flag; it re-checks stop_requested_ each iteration.
}

void MusicController::EnsureIdleForMusic() {
    auto& app = Application::GetInstance();
    // Silence the microphone pipeline so music does not trigger the wake word / TTS.
    app.GetAudioService().EnableWakeWordDetection(false);
}

void MusicController::TeardownDecoder() {
    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    if (decoder_ != nullptr) {
        MP3FreeDecoder(decoder_);
        decoder_ = nullptr;
    }
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
        resampler_in_rate_ = 0;
    }
}

void MusicController::WorkerLoop(const std::string& uri) {
    EnsureIdleForMusic();

    auto& app = Application::GetInstance();
    auto& audio_service = app.GetAudioService();
    auto codec = Board::GetInstance().GetAudioCodec();
    const int out_rate = codec != nullptr ? codec->output_sample_rate() : 16000;

    decoder_ = MP3InitDecoder();
    if (decoder_ == nullptr) {
        ESP_LOGE(TAG, "failed to init MP3 decoder");
        state_.store(State::kIdle);
        return;
    }

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(kStreamTimeoutMs);
    http->SetHeader("User-Agent", "PinkieBot/1.0");
    http->SetHeader("Accept", "*/*");
    http->SetHeader("Range", "bytes=0-");

    bool opened_ok = false;
    if (auto opened = http->Open("GET", uri); opened) {
        opened_ok = true;
    }
    int status_value = -1;
    if (opened_ok) {
        auto status = http->GetStatusCode();
        if (status) {
            status_value = *status;
        }
    }
    if (!opened_ok || (status_value != 200 && status_value != 206)) {
        ESP_LOGE(TAG, "music stream: open failed (status %d) for %s", status_value, uri.c_str());
        if (opened_ok) {
            http->Close();
        }
        MP3FreeDecoder(decoder_);
        decoder_ = nullptr;
        state_.store(State::kIdle);
        return;
    }

    // Heap buffers reused across the whole stream. Keeping them heap-allocated satisfies
    // -Werror=frame-larger-than=1536 AND avoids per-frame new/delete, which was a source of
    // stutter. `acc` accumulates PCM so we push ~150 ms per task instead of one tiny frame.
    std::vector<uint8_t> buf;
    buf.reserve(96 * 1024);
    bool id3_skipped = false;
    const size_t kPrefill = 32 * 1024;   // pull this much before decoding to ride out TLS jitter
    const size_t kHighWater = 96 * 1024; // cap buffered network bytes
    std::vector<int16_t> pcm(2304);
    std::vector<char> chunk(4096);
    std::vector<int16_t> mono;
    mono.reserve(2304);
    std::vector<int16_t> out;
    out.reserve(4096);
    std::vector<int16_t> acc;
    const int chunk_samples = (out_rate * 150) / 1000;  // ~150 ms of mono samples per task
    acc.reserve(chunk_samples * 2);

    ESP_LOGI(TAG, "music playback started: %s", uri.c_str());

    // Prefill: buffer a chunk of the stream before decoding so a slow/TLS link does not
    // immediately underrun the 2-slot playback queue.
    while (!stop_requested_.load() && buf.size() < kPrefill) {
        auto r = http->Read(chunk.data(), chunk.size());
        if (!r) break;
        size_t n = *r;
        if (n == 0) break;  // stream ended before prefill completed
        buf.insert(buf.end(), chunk.data(), chunk.data() + n);
    }

    while (!stop_requested_.load()) {
        // Pause ONLY while the assistant is actively speaking (it owns the speaker). In
        // idle/listening the speaker is free, so music keeps flowing. Gating on != Idle was
        // the bug: the device lives in listening and never returns to idle, starving the PCM.
        DeviceState dev_state = app.GetDeviceState();
        if (dev_state == kDeviceStateSpeaking) {
            state_.store(State::kPaused);
            vTaskDelay(pdMS_TO_TICKS(80));
            continue;
        }
        state_.store(State::kPlaying);

        // Top up the input buffer from HTTP while below the high-water mark.
        if (buf.size() < kHighWater) {
            auto r = http->Read(chunk.data(), chunk.size());
            if (!r) {
                if (buf.empty()) {
                    ESP_LOGW(TAG, "music stream read error");
                    break;
                }
            } else {
                size_t n = *r;
                if (n > 0) {
                    buf.insert(buf.end(), chunk.data(), chunk.data() + n);
                } else if (buf.empty()) {
                    break;  // stream exhausted and nothing left to decode
                }
            }
        }

        if (!id3_skipped) {
            size_t id3 = Id3TagSize(buf.data(), buf.size());
            if (id3 == 0 && buf.size() >= 10) {
                id3_skipped = true;  // no ID3 header
            } else if (id3 > 0) {
                buf.erase(buf.begin(), buf.begin() + id3);
                id3_skipped = true;
            }
        }

        // Decode as many complete frames as the buffer holds, appending to `acc`.
        uint8_t* read_ptr = buf.data();
        int bytes_left = static_cast<int>(buf.size());
        bool decoded_any = false;

        while (!stop_requested_.load() && bytes_left > 0) {
            int sync = MP3FindSyncWord(read_ptr, bytes_left);
            if (sync < 0) {
                bytes_left = 0;  // no sync in the rest; discard and refill
                break;
            }
            read_ptr += sync;
            bytes_left -= sync;

            int ret = MP3Decode(decoder_, &read_ptr, &bytes_left, pcm.data(), 0);
            if (ret != ERR_MP3_NONE) {
                if (bytes_left > 1) {
                    read_ptr++;
                    bytes_left--;
                    continue;
                }
                break;
            }

            MP3FrameInfo info;
            MP3GetLastFrameInfo(decoder_, &info);
            if (info.samprate == 0 || info.nChans == 0 || info.outputSamps <= 0) {
                continue;
            }
            decoded_any = true;

            // Downmix to mono (reuse `mono`).
            const int16_t* pcm_mono;
            int mono_samples;
            if (info.nChans == 2) {
                mono_samples = info.outputSamps / 2;
                mono.resize(mono_samples);
                for (int i = 0; i < mono_samples; ++i) {
                    mono[i] = static_cast<int16_t>((pcm[i * 2] + pcm[i * 2 + 1]) / 2);
                }
                pcm_mono = mono.data();
            } else {
                mono_samples = info.outputSamps;
                pcm_mono = pcm.data();
            }

            // Resample to the codec output rate when it differs (reuse `out`).
            const int16_t* push_pcm = pcm_mono;
            int push_samples = mono_samples;
            if (info.samprate != out_rate) {
                if (resampler_ == nullptr || resampler_in_rate_ != info.samprate) {
                    if (resampler_ != nullptr) {
                        esp_ae_rate_cvt_close(resampler_);
                        resampler_ = nullptr;
                    }
                    esp_ae_rate_cvt_cfg_t rc = {};
                    rc.src_rate = static_cast<uint32_t>(info.samprate);
                    rc.dest_rate = static_cast<uint32_t>(out_rate);
                    rc.channel = ESP_AUDIO_MONO;
                    rc.bits_per_sample = ESP_AUDIO_BIT16;
                    rc.complexity = 2;
                    rc.perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED;
                    // Check the handle, not the return enum (see audio_service.cc).
                    esp_ae_rate_cvt_open(&rc, &resampler_);
                    if (resampler_ == nullptr) {
                        ESP_LOGE(TAG, "resampler open failed (%d -> %d)", info.samprate, out_rate);
                    } else {
                        resampler_in_rate_ = info.samprate;
                    }
                }
                if (resampler_ != nullptr) {
                    uint32_t target = 0;
                    esp_ae_rate_cvt_get_max_out_sample_num(resampler_, mono_samples, &target);
                    out.resize(target);
                    uint32_t actual = target;
                    esp_ae_rate_cvt_process(resampler_, (esp_ae_sample_t)pcm_mono, mono_samples,
                                            (esp_ae_sample_t)out.data(), &actual);
                    push_pcm = out.data();
                    push_samples = static_cast<int>(actual);
                }
            }

            int frame_ms = (info.outputSamps * 1000) / (info.samprate * info.nChans);
            position_ms_.fetch_add(frame_ms > 0 ? frame_ms : 0);

            acc.insert(acc.end(), push_pcm, push_pcm + push_samples);
            if (static_cast<int>(acc.size()) >= chunk_samples) {
                std::vector<int16_t> task(acc.begin(), acc.end());
                acc.clear();
                audio_service.PushPcmToPlaybackQueue(std::move(task), position_ms_.load(), true);
            }
        }

        // Keep the undecodable tail (partial frame) for the next refill.
        if (bytes_left > 0) {
            std::vector<uint8_t> tail(read_ptr, read_ptr + bytes_left);
            buf.swap(tail);
        } else {
            buf.clear();
        }
        if (!decoded_any && buf.size() > kHighWater) {
            buf.clear();  // avoid unbounded growth on a corrupt stream
        }
    }

    // Flush any PCM accumulated below the chunk threshold so the tail still plays.
    if (!acc.empty() && !stop_requested_.load()) {
        std::vector<int16_t> task(acc.begin(), acc.end());
        acc.clear();
        audio_service.PushPcmToPlaybackQueue(std::move(task), position_ms_.load(), true);
    }

    http->Close();
    ESP_LOGI(TAG, "music playback stopped");

    std::lock_guard<std::mutex> lock(ctrl_mutex_);
    if (decoder_ != nullptr) {
        MP3FreeDecoder(decoder_);
        decoder_ = nullptr;
    }
    if (resampler_ != nullptr) {
        esp_ae_rate_cvt_close(resampler_);
        resampler_ = nullptr;
        resampler_in_rate_ = 0;
    }

    state_.store(State::kIdle);
    // Restore the microphone pipeline once music is done.
    app.GetAudioService().EnableWakeWordDetection(true);
}
