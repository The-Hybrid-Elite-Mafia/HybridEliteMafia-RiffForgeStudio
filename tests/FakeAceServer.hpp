#pragma once
// A stand-in for Steven's local ACE-Step 1.5 server, for tests and the
// harness only. It answers /release_task, /query_result and /v1/audio in
// the shapes ACE-Step 1.5's docs/en/API.md documents, and returns a real
// WAV: the "song" is a 220 Hz tone; an "extract" returns a tone whose
// pitch depends on the track class asked for, so each stem is distinct.
// It records the last request body so checks can read what was sent.
#include "ai/AceStepLocalBridge.hpp"
#include "project/WavIo.hpp"

#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace hem::test::fakeace {

inline std::mutex& mu() { static std::mutex m; return m; }
inline std::vector<std::string>& bodies() { static std::vector<std::string> b; return b; }
inline std::atomic<int>& counter() { static std::atomic<int> c{0}; return c; }

inline std::string fieldOf(const std::string& body, const std::string& name) {
    const std::string key = "name=\"" + name + "\"";
    auto p = body.find(key);
    if (p == std::string::npos) return {};
    p = body.find("\r\n\r\n", p);
    if (p == std::string::npos) return {};
    p += 4;
    const auto e = body.find("\r\n--", p);
    return body.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

inline std::vector<std::uint8_t> toneWav(double hz, double seconds) {
    hem::project::WavBuffer w;
    w.sampleRate = 48000; w.numChannels = 2;
    const auto n = static_cast<std::size_t>(seconds * 48000.0);
    w.channels.assign(2, std::vector<float>(n, 0.0f));
    for (std::size_t i = 0; i < n; ++i) {
        const float v = static_cast<float>(0.3 * std::sin(2.0 * 3.14159265358979 * hz * static_cast<double>(i) / 48000.0));
        w.channels[0][i] = v; w.channels[1][i] = v;
    }
    return hem::project::buildWavBytes(w, hem::project::WavFormat::Pcm16);
}

inline std::vector<std::uint8_t> respond(const std::string& method, const std::string& path,
                                         const std::vector<std::uint8_t>& body,
                                         const std::string&, int& status) {
    status = 200;
    auto text = [](const std::string& s) { return std::vector<std::uint8_t>(s.begin(), s.end()); };
    if (method == "POST" && path == "/release_task") {
        const std::string b(body.begin(), body.end());
        { std::lock_guard<std::mutex> l(mu()); bodies().push_back(b); }
        const int n = ++counter();
        const std::string task = fieldOf(b, "task_type");
        // The task id carries what to send back: mix, or which class.
        std::string id = "fake" + std::to_string(n) + "-" + task;
        if (task == "extract") {
            const std::string ins = fieldOf(b, "instruction");
            const auto a = ins.find("the "), e = ins.find(" track");
            if (a != std::string::npos && e != std::string::npos) id += "-" + ins.substr(a + 4, e - a - 4);
        }
        return text(R"({"data":{"task_id":")" + id + R"(","status":"queued","queue_position":1},"code":200,"error":null})");
    }
    if (method == "POST" && path == "/query_result") {
        const std::string b(body.begin(), body.end());
        const auto a = b.find("[\""), e = b.find("\"]");
        const std::string id = (a != std::string::npos && e != std::string::npos) ? b.substr(a + 2, e - a - 2) : "x";
        return text(R"({"data":[{"task_id":")" + id + R"(","status":1,"result":"[{\"file\": \"/v1/audio?path=%2Ftmp%2F)" +
                    id + R"(.wav\", \"wave\": \"\", \"status\": 1}]"}],"code":200,"error":null})");
    }
    if (method == "GET" && path.rfind("/v1/audio", 0) == 0) {
        // Song = 220 Hz; each extracted class its own pitch.
        static const char* classes[] = {"VOCALS", "GUITAR", "STRINGS", "BASS", "DRUMS", "WOODWINDS",
                                        "PERCUSSION", "SYNTH", "BACKING_VOCALS"};
        double hz = 220.0;
        for (int i = 0; i < 9; ++i)
            if (path.find(classes[i]) != std::string::npos) hz = 300.0 + 50.0 * i;
        return toneWav(hz, 1.0);
    }
    status = 404;
    return {};
}

inline void install() { hem::ai::AceStepLocalBridge::setGlobalTestResponder(&respond); }
inline void remove()  { hem::ai::AceStepLocalBridge::setGlobalTestResponder(nullptr); }
inline std::string lastBody() { std::lock_guard<std::mutex> l(mu()); return bodies().empty() ? std::string() : bodies().back(); }

} // namespace hem::test::fakeace
