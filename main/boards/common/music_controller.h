#ifndef __MUSIC_CONTROLLER_H__
#define __MUSIC_CONTROLLER_H__

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <esp_ae_rate_cvt.h>

#include "mcp_server.h"

// MP3 decoder (Real Helix / esp-libhelix-mp3 managed component).
extern "C" {
#include "mp3dec.h"
}

// MusicController is the single music interface for PinkieBot. It is reused by:
//   - MCP tools registered in Initialize() (voice control), and
//   - the future Home Assistant `media_player.pinkiebot` entity over WebSocketControlServer.
//
// Design (agreed architecture, read-only analysis phase now over):
//   * MP3 only, exclusive playback: music and assistant voice never play at once.
//   * PCM is pushed into the EXISTING AudioService playback queue (PushPcmToPlaybackQueue),
//     so there is a single speaker path — no second audio pipeline like the Maggotxy reference.
//   * Sources: direct MP3 URL/stream (PlayUri) and a pluggable named search (PlayNamed) that
//     resolves song->stream URL via a configurable API base, so the design is not tied to one
//     music service (Yandex Music can be fronted by a user-provided proxy URL).
class MusicController {
public:
    enum class State { kIdle, kPlaying, kPaused };

    MusicController() = default;
    ~MusicController();

    // Register MCP tools. Safe to call once from a board's InitializeTools().
    void Initialize();

    // Playback control. These are also the semantics the HA media_player maps onto.
    bool PlayUri(const std::string& uri);
    bool PlayNamed(const std::string& song, const std::string& artist);
    void Stop();

    bool IsPlaying() const { return state_.load() == State::kPlaying; }
    State GetState() const { return state_.load(); }
    uint32_t PositionMs() const { return position_ms_.load(); }
    const std::string& CurrentSource() const { return current_source_; }

private:
    void WorkerLoop(const std::string& uri);
    void TeardownDecoder();
    void EnsureIdleForMusic();

    std::atomic<State> state_{State::kIdle};
    std::atomic<bool> stop_requested_{false};
    std::atomic<uint32_t> position_ms_{0};

    std::thread worker_;
    std::mutex ctrl_mutex_;

    HMP3Decoder decoder_ = nullptr;
    esp_ae_rate_cvt_handle_t resampler_ = nullptr;
    int resampler_in_rate_ = 0;

    std::string current_source_;
};

#endif  // __MUSIC_CONTROLLER_H__
