#include "ai/OllamaClient.hpp"
#include "ai/MiniJson.hpp"
#include "core/Platform.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>

#if HEM_WINDOWS
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <winhttp.h>
    #pragma comment(lib, "winhttp.lib")
#else
    #include <arpa/inet.h>
    #include <errno.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <sys/time.h>
    #include <unistd.h>
#endif

namespace hem::ai {

namespace {
std::atomic<OllamaClient::Responder> g_responder{nullptr};
} // namespace

void OllamaClient::setGlobalTestResponder(Responder r) noexcept { g_responder.store(r); }

bool OllamaClient::isLoopbackHost(const std::string& host) noexcept {
    return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

bool OllamaClient::setServer(const std::string& host, int port) {
    const std::string h = host.empty() ? std::string("127.0.0.1") : host;
    if (!isLoopbackHost(h) || port <= 0 || port > 65535) return false;
    host_ = (h == "localhost") ? std::string("127.0.0.1") : h;
    port_ = port;
    return true;
}

bool decodeChunked(const std::string& in, std::string& out) {
    out.clear();
    std::size_t pos = 0;
    for (;;) {
        const auto eol = in.find("\r\n", pos);
        if (eol == std::string::npos) return false;
        std::string sizeLine = in.substr(pos, eol - pos);
        const auto semi = sizeLine.find(';');
        if (semi != std::string::npos) sizeLine.resize(semi);
        if (sizeLine.empty() || sizeLine.size() > 8) return false;
        std::size_t n = 0;
        for (const char c : sizeLine) {
            int h;
            if (c >= '0' && c <= '9') h = c - '0';
            else if (c >= 'a' && c <= 'f') h = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') h = c - 'A' + 10;
            else return false;
            n = n * 16 + static_cast<std::size_t>(h);
        }
        pos = eol + 2;
        if (n == 0) return true;               // trailers (if any) ignored
        if (pos + n + 2 > in.size()) return false;
        out.append(in, pos, n);
        pos += n;
        if (in.compare(pos, 2, "\r\n") != 0) return false;
        pos += 2;
    }
}

#if HEM_WINDOWS

std::string OllamaClient::perform(const std::string& method, const std::string& path,
                                  const std::string& body, int& httpStatusOut) {
    if (auto r = g_responder.load()) return r(method, path, body, httpStatusOut);
    httpStatusOut = 0;

    HINTERNET sess = ::WinHttpOpen(L"HEM RiffForge Arranger/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) return {};
    // Connect fast (it is this computer); wait long for the model to think.
    const int waitMs = timeoutSec_ * 1000;
    ::WinHttpSetTimeouts(sess, 5000, 5000, 30000, waitMs);
    std::wstring whost(host_.begin(), host_.end());
    HINTERNET conn = ::WinHttpConnect(sess, whost.c_str(), static_cast<INTERNET_PORT>(port_), 0);
    if (!conn) { ::WinHttpCloseHandle(sess); return {}; }
    std::wstring wmethod(method.begin(), method.end());
    std::wstring wpath(path.begin(), path.end());
    HINTERNET req = ::WinHttpOpenRequest(conn, wmethod.c_str(), wpath.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) { ::WinHttpCloseHandle(conn); ::WinHttpCloseHandle(sess); return {}; }

    const wchar_t* hdr = L"Content-Type: application/json\r\n";
    BOOL sent = ::WinHttpSendRequest(req,
        body.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr,
        body.empty() ? 0 : static_cast<DWORD>(-1L),
        body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
        static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0);
    if (!sent || !::WinHttpReceiveResponse(req, nullptr)) {
        ::WinHttpCloseHandle(req); ::WinHttpCloseHandle(conn); ::WinHttpCloseHandle(sess);
        return {};
    }
    DWORD statusCode = 0, szLen = sizeof(statusCode);
    ::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &szLen, WINHTTP_NO_HEADER_INDEX);
    httpStatusOut = static_cast<int>(statusCode);

    std::string out;
    for (;;) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
        const std::size_t old = out.size();
        out.resize(old + avail);
        DWORD read = 0;
        if (!::WinHttpReadData(req, out.data() + old, avail, &read)) { out.resize(old); break; }
        out.resize(old + read);
        if (out.size() > 16u * 1024u * 1024u) break;     // runaway reply
    }
    ::WinHttpCloseHandle(req);
    ::WinHttpCloseHandle(conn);
    ::WinHttpCloseHandle(sess);
    return out;
}

#else

std::string OllamaClient::perform(const std::string& method, const std::string& path,
                                  const std::string& body, int& httpStatusOut) {
    if (auto r = g_responder.load()) return r(method, path, body, httpStatusOut);
    httpStatusOut = 0;

    const bool v6 = (host_ == "::1");
    const int sock = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return {};
    timeval tv{};
    tv.tv_sec = timeoutSec_;
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    timeval tvs{};
    tvs.tv_sec = 30;
    ::setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tvs, sizeof tvs);

    int rc = -1;
    if (v6) {
        sockaddr_in6 sa{};
        sa.sin6_family = AF_INET6;
        sa.sin6_port = htons(static_cast<std::uint16_t>(port_));
        sa.sin6_addr = in6addr_loopback;
        rc = ::connect(sock, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    } else {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<std::uint16_t>(port_));
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        rc = ::connect(sock, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    }
    if (rc < 0) { ::close(sock); return {}; }

    std::string req = method + " " + path + " HTTP/1.1\r\n";
    req += "Host: " + host_ + ":" + std::to_string(port_) + "\r\n";
    req += "Connection: close\r\nUser-Agent: HEM-RiffForge-Arranger/1.0\r\n";
    if (!body.empty()) req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
    req += body;
    std::size_t sentTotal = 0;
    while (sentTotal < req.size()) {
        const auto n = ::send(sock, req.data() + sentTotal, req.size() - sentTotal, 0);
        if (n <= 0) { ::close(sock); return {}; }
        sentTotal += static_cast<std::size_t>(n);
    }
    std::string raw;
    char buf[8192];
    for (;;) {
        const auto n = ::recv(sock, buf, sizeof buf, 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
        if (raw.size() > 16u * 1024u * 1024u) break;
    }
    ::close(sock);

    if (raw.rfind("HTTP/", 0) != 0) return {};
    const auto sp1 = raw.find(' ');
    if (sp1 == std::string::npos) return {};
    httpStatusOut = std::atoi(raw.c_str() + sp1 + 1);
    const auto hdrEnd = raw.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) return {};
    std::string headers = raw.substr(0, hdrEnd);
    for (auto& c : headers) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    std::string bodyOut = raw.substr(hdrEnd + 4);
    if (headers.find("transfer-encoding: chunked") != std::string::npos) {
        std::string dec;
        if (!decodeChunked(bodyOut, dec)) { httpStatusOut = 0; return {}; }
        return dec;
    }
    return bodyOut;
}

#endif

bool OllamaClient::isServerUp() {
    int status = 0;
    (void)perform("GET", "/api/version", {}, status);
    return status == 200;
}

std::vector<std::string> OllamaClient::listModels() {
    std::vector<std::string> out;
    int status = 0;
    const std::string body = perform("GET", "/api/tags", {}, status);
    if (status != 200) return out;
    const auto pr = json::parse(body);
    if (!pr.ok) return out;
    const json::Value* models = pr.value.find("models");
    if (!models || !models->isArray()) return out;
    for (const auto& m : models->items()) {
        const json::Value* name = m.find("name");
        if (!name || !name->isString()) name = m.find("model");
        if (name && name->isString() && !name->asString().empty()) out.push_back(name->asString());
    }
    return out;
}

OllamaClient::ChatResult OllamaClient::chat(const std::string& model,
                                            const std::vector<ChatMessage>& messages,
                                            const std::string& formatSchemaJson,
                                            double temperature) {
    ChatResult r;
    if (model.empty()) { r.error = "no AI model picked"; return r; }

    json::Value schema;
    if (!formatSchemaJson.empty()) {
        auto sp = json::parse(formatSchemaJson);
        if (!sp.ok) { r.error = "internal: bad reply schema (" + sp.error + ")"; return r; }
        schema = std::move(sp.value);
    }

    auto buildBody = [&](bool withThinkSwitch) {
        json::Value root = json::Value::makeObject();
        root.set("model", json::Value::makeString(model));
        json::Value msgs = json::Value::makeArray();
        for (const auto& m : messages) {
            json::Value o = json::Value::makeObject();
            o.set("role", json::Value::makeString(m.role));
            o.set("content", json::Value::makeString(m.content));
            msgs.push(std::move(o));
        }
        root.set("messages", std::move(msgs));
        root.set("stream", json::Value::makeBool(false));
        if (withThinkSwitch) root.set("think", json::Value::makeBool(false));
        if (!formatSchemaJson.empty()) root.set("format", schema);
        json::Value opts = json::Value::makeObject();
        opts.set("temperature", json::Value::makeNumber(temperature));
        root.set("options", std::move(opts));
        return json::write(root);
    };

    const auto t0 = std::chrono::steady_clock::now();
    int status = 0;
    std::string resp = perform("POST", "/api/chat", buildBody(true), status);
    if (status == 400 && resp.find("think") != std::string::npos)
        resp = perform("POST", "/api/chat", buildBody(false), status);
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    r.httpStatus = status;

    if (status == 0) {
        r.error = "Ollama did not answer at " + host_ + ":" + std::to_string(port_) +
                  " (is it running? it may also have taken longer than " +
                  std::to_string(timeoutSec_) + " s)";
        return r;
    }
    const auto pr = json::parse(resp);
    if (status != 200) {
        std::string why;
        if (pr.ok)
            if (const json::Value* e = pr.value.find("error"); e && e->isString()) why = e->asString();
        r.error = "Ollama said no (HTTP " + std::to_string(status) + ")" + (why.empty() ? "" : ": " + why.substr(0, 200));
        return r;
    }
    if (!pr.ok) { r.error = "Ollama's answer was not readable (" + pr.error + ")"; return r; }
    const json::Value* msg = pr.value.find("message");
    const json::Value* content = msg ? msg->find("content") : nullptr;
    if (!content || !content->isString()) { r.error = "Ollama's answer had no message"; return r; }
    r.content = content->asString();
    r.ok = true;
    return r;
}

} // namespace hem::ai
