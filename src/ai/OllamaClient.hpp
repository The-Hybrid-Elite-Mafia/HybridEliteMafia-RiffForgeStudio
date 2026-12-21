#pragma once

#include <string>
#include <vector>

namespace hem::ai {

// Client for a local Ollama server (default http://127.0.0.1:11434).
//
// Offline rule: it only ever connects to this computer. setServer()
// refuses any host other than 127.0.0.1 / localhost / ::1, so a typo or a
// bad setting cannot send a prompt over the internet.
//
// Every call blocks until the server answers or the timeout passes, so
// call it from a worker thread, never the UI or audio thread.
class OllamaClient {
public:
    struct ChatMessage {
        std::string role;      // "system", "user" or "assistant"
        std::string content;
    };

    struct ChatResult {
        bool        ok = false;
        std::string content;   // the assistant's reply text
        std::string error;     // plain-words reason when !ok
        int         httpStatus = 0;
        double      seconds = 0.0;
    };

    OllamaClient() = default;

    // False (and nothing changes) if host is not this computer.
    bool setServer(const std::string& host, int port);
    const std::string& host() const noexcept { return host_; }
    int                port() const noexcept { return port_; }

    void setTimeoutSeconds(int s) noexcept { timeoutSec_ = (s < 5) ? 5 : (s > 900 ? 900 : s); }
    int  timeoutSeconds() const noexcept   { return timeoutSec_; }

    // Is Ollama answering? (GET /api/version)
    bool isServerUp();

    // Names of the installed models (GET /api/tags), e.g. "qwen3:8b".
    // Empty if the server is down or has no models.
    std::vector<std::string> listModels();

    // POST /api/chat with stream=false. `formatSchemaJson` (may be empty)
    // is sent as Ollama's "format" field: a JSON schema the reply must
    // follow. Thinking is switched off for models that think; if the
    // server is too old to understand that switch the request is retried
    // once without it.
    ChatResult chat(const std::string& model,
                    const std::vector<ChatMessage>& messages,
                    const std::string& formatSchemaJson,
                    double temperature = 0.6);

    // Test hook: if set, every HTTP call goes here instead of the network.
    using Responder = std::string (*)(const std::string& method, const std::string& path,
                                      const std::string& body, int& httpStatusOut);
    static void setGlobalTestResponder(Responder r) noexcept;

    static bool isLoopbackHost(const std::string& host) noexcept;

private:
    std::string perform(const std::string& method, const std::string& path,
                        const std::string& body, int& httpStatusOut);

    std::string host_ = "127.0.0.1";
    int         port_ = 11434;
    int         timeoutSec_ = 240;
};

// Decode an HTTP/1.1 chunked body. Returns false if it is malformed.
// Public for testing.
bool decodeChunked(const std::string& in, std::string& out);

} // namespace hem::ai
