#include "ai/AceStepLocalBridge.hpp"
#include "core/Platform.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>

#if HEM_WINDOWS
    // On the Windows shipping target, the bridge talks over WinHTTP.
    // WinHTTP headers are excluded from the Linux sandbox build because
    // the sandbox has no SDK for them; the fallback POSIX-socket client
    // below handles every Linux test and CI run.
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>   // winhttp.h depends on LPWSTR/DWORD/BOOL etc.
    #include <winhttp.h>
    #pragma comment(lib, "winhttp.lib")
#else
    #include <arpa/inet.h>
    #include <errno.h>
    #include <netdb.h>
    #include <netinet/in.h>
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <unistd.h>
#endif

namespace hem::ai {

namespace {
std::atomic<AceStepLocalBridge::Responder> g_testResponder{nullptr};

std::string urlEncode(const std::string& v) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : v) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out.push_back(static_cast<char>(c));
        else { out.push_back('%'); out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
    }
    return out;
}
} // namespace

void AceStepLocalBridge::setGlobalTestResponder(Responder r) noexcept { g_testResponder.store(r); }

std::string makeMultipartBoundary() {
    const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream os;
    os << "----HEMForgeBoundary" << ns;
    return os.str();
}

std::vector<std::uint8_t> buildMultipartBody(const std::vector<MultipartPart>& parts,
                                             const std::string& boundary) {
    std::vector<std::uint8_t> out;
    auto writeStr = [&](const std::string& s) {
        out.insert(out.end(), s.begin(), s.end());
    };
    for (const auto& p : parts) {
        writeStr("--" + boundary + "\r\n");
        if (!p.filename.empty()) {
            writeStr("Content-Disposition: form-data; name=\"" + p.name
                     + "\"; filename=\"" + p.filename + "\"\r\n");
            writeStr("Content-Type: " +
                     (p.contentType.empty() ? "application/octet-stream" : p.contentType) + "\r\n\r\n");
        } else {
            writeStr("Content-Disposition: form-data; name=\"" + p.name + "\"\r\n");
            if (!p.contentType.empty()) writeStr("Content-Type: " + p.contentType + "\r\n");
            writeStr("\r\n");
        }
        out.insert(out.end(), p.data.begin(), p.data.end());
        writeStr("\r\n");
    }
    writeStr("--" + boundary + "--\r\n");
    return out;
}

std::string buildMultipartContentTypeHeader(const std::string& boundary) {
    return "multipart/form-data; boundary=" + boundary;
}

std::string extractJsonString(const std::string& body, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    auto p = body.find(needle);
    if (p == std::string::npos) return {};
    p = body.find(':', p);
    if (p == std::string::npos) return {};
    ++p;
    while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
    if (p >= body.size() || body[p] != '"') return {};
    ++p;
    std::string out;
    while (p < body.size() && body[p] != '"') {
        if (body[p] == '\\' && p + 1 < body.size()) {
            out.push_back(body[p + 1]);
            p += 2;
        } else {
            out.push_back(body[p]);
            ++p;
        }
    }
    return out;
}

float extractJsonNumber(const std::string& body, const std::string& key, float dflt) {
    const std::string needle = "\"" + key + "\"";
    auto p = body.find(needle);
    if (p == std::string::npos) return dflt;
    p = body.find(':', p);
    if (p == std::string::npos) return dflt;
    ++p;
    while (p < body.size() && std::isspace(static_cast<unsigned char>(body[p]))) ++p;
    std::size_t end = p;
    while (end < body.size() && (std::isdigit(static_cast<unsigned char>(body[end]))
                                 || body[end] == '.' || body[end] == '-' || body[end] == '+'
                                 || body[end] == 'e' || body[end] == 'E')) ++end;
    if (end == p) return dflt;
    try { return std::stof(body.substr(p, end - p)); }
    catch (...) { return dflt; }
}

// ---------------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------------

#if HEM_WINDOWS

std::vector<std::uint8_t>
AceStepLocalBridge::perform(const std::string& method, const std::string& path,
                            const std::vector<std::uint8_t>& body,
                            const std::string& contentType,
                            int& httpStatusOut) {
    if (testResponder_) return testResponder_(method, path, body, contentType, httpStatusOut);
    if (auto g = g_testResponder.load()) return g(method, path, body, contentType, httpStatusOut);
    httpStatusOut = 0;

    HINTERNET sess = ::WinHttpOpen(L"HEM RiffForge/0.1",
        WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!sess) return {};
    std::wstring whost(host_.begin(), host_.end());
    HINTERNET conn = ::WinHttpConnect(sess, whost.c_str(),
        static_cast<INTERNET_PORT>(port_), 0);
    if (!conn) { ::WinHttpCloseHandle(sess); return {}; }

    std::wstring wmethod(method.begin(), method.end());
    std::wstring wpath(path.begin(), path.end());
    HINTERNET req = ::WinHttpOpenRequest(conn, wmethod.c_str(), wpath.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (!req) { ::WinHttpCloseHandle(conn); ::WinHttpCloseHandle(sess); return {}; }

    std::wstring headers;
    if (!contentType.empty()) {
        const std::string h = "Content-Type: " + contentType + "\r\n";
        headers.assign(h.begin(), h.end());
    }

    BOOL sent = ::WinHttpSendRequest(req, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS
                                                          : headers.c_str(),
        headers.empty() ? 0 : -1L,
        const_cast<unsigned char*>(body.data()),
        static_cast<DWORD>(body.size()),
        static_cast<DWORD>(body.size()), 0);
    if (!sent || !::WinHttpReceiveResponse(req, nullptr)) {
        ::WinHttpCloseHandle(req); ::WinHttpCloseHandle(conn); ::WinHttpCloseHandle(sess);
        return {};
    }

    DWORD statusCode = 0;
    DWORD szLen = sizeof(statusCode);
    ::WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &szLen, WINHTTP_NO_HEADER_INDEX);
    httpStatusOut = static_cast<int>(statusCode);

    std::vector<std::uint8_t> out;
    for (;;) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(req, &avail) || avail == 0) break;
        std::vector<std::uint8_t> chunk(avail);
        DWORD read = 0;
        if (!::WinHttpReadData(req, chunk.data(), avail, &read)) break;
        out.insert(out.end(), chunk.begin(), chunk.begin() + read);
    }

    ::WinHttpCloseHandle(req);
    ::WinHttpCloseHandle(conn);
    ::WinHttpCloseHandle(sess);
    return out;
}

#else

std::vector<std::uint8_t>
AceStepLocalBridge::perform(const std::string& method, const std::string& path,
                            const std::vector<std::uint8_t>& body,
                            const std::string& contentType,
                            int& httpStatusOut) {
    if (testResponder_) return testResponder_(method, path, body, contentType, httpStatusOut);
    if (auto g = g_testResponder.load()) return g(method, path, body, contentType, httpStatusOut);
    httpStatusOut = 0;

    // Minimal HTTP/1.1 POSIX client; only connects to 127.0.0.1 per spec.
    const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return {};

    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(static_cast<std::uint16_t>(port_));
    if (::inet_pton(AF_INET, host_.c_str(), &sa.sin_addr) <= 0) { ::close(sock); return {}; }

    if (::connect(sock, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) < 0) {
        ::close(sock); return {};
    }

    std::ostringstream header;
    header << method << " " << path << " HTTP/1.1\r\n"
           << "Host: " << host_ << ":" << port_ << "\r\n"
           << "Connection: close\r\n"
           << "User-Agent: HEM-RiffForge/0.1\r\n";
    if (!contentType.empty()) header << "Content-Type: " << contentType << "\r\n";
    header << "Content-Length: " << body.size() << "\r\n\r\n";
    const std::string hs = header.str();
    if (::send(sock, hs.data(), hs.size(), 0) < 0) { ::close(sock); return {}; }
    if (!body.empty() && ::send(sock, body.data(), body.size(), 0) < 0) { ::close(sock); return {}; }

    // Read response
    std::vector<std::uint8_t> raw;
    char buf[4096];
    for (;;) {
        const auto n = ::recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.insert(raw.end(), buf, buf + n);
    }
    ::close(sock);

    // Parse status line + split body.
    const std::string s(raw.begin(), raw.end());
    if (s.rfind("HTTP/", 0) != 0) return {};
    const auto sp1 = s.find(' ');
    const auto sp2 = (sp1 == std::string::npos) ? std::string::npos : s.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return {};
    httpStatusOut = std::atoi(s.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
    const auto hdrEnd = s.find("\r\n\r\n");
    if (hdrEnd == std::string::npos) return {};
    return {raw.begin() + static_cast<std::ptrdiff_t>(hdrEnd + 4), raw.end()};
}

#endif

bool AceStepLocalBridge::isServerUp() {
    int status = 0;
    (void)perform("GET", "/", {}, "", status);
    return status > 0;
}

ReleaseTaskResponse AceStepLocalBridge::postReleaseTask(const ReleaseTaskRequest& req) {
    ReleaseTaskResponse out{};

    TagSet cleaned = req.tags;
    cleaned.applyHemVocalRules();

    const std::string boundary = makeMultipartBoundary();
    std::vector<MultipartPart> parts;

    auto strToBytes = [](const std::string& s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };

    // ACE-Step 1.5 /release_task form fields (docs/en/API.md): the style
    // tags go in "prompt"; length is "audio_duration".
    const std::string tagsField   = cleaned.toTagsField();
    const std::string lyricsField = req.lyrics.toLyricsField();
    const std::string bpmField    = std::to_string(static_cast<int>(req.bpm + 0.5));
    const std::string durField    = std::to_string(req.durationSeconds);
    const std::string acsField    = std::to_string(req.audioCoverStrength);
    const std::string isField     = std::to_string(req.inferenceSteps);
    const std::string gsField     = std::to_string(req.guidanceScale);

    parts.push_back({"prompt",               "", "text/plain", strToBytes(tagsField)});
    parts.push_back({"lyrics",               "", "text/plain", strToBytes(lyricsField)});
    parts.push_back({"bpm",                  "", "text/plain", strToBytes(bpmField)});
    if (req.durationSeconds > 0)   // 0: as long as the source audio (extract)
        parts.push_back({"audio_duration",   "", "text/plain", strToBytes(durField)});
    parts.push_back({"audio_cover_strength", "", "text/plain", strToBytes(acsField)});
    parts.push_back({"inference_steps",      "", "text/plain", strToBytes(isField)});
    parts.push_back({"guidance_scale",       "", "text/plain", strToBytes(gsField)});
    parts.push_back({"task_type",            "", "text/plain", strToBytes(req.taskType)});
    parts.push_back({"batch_size",           "", "text/plain", strToBytes(std::to_string(req.batchSize))});
    parts.push_back({"audio_format",         "", "text/plain", strToBytes(req.audioFormat)});
    if (!req.instruction.empty())
        parts.push_back({"instruction",      "", "text/plain", strToBytes(req.instruction)});

    // The riff (or the song to pull a stem out of) as the source audio.
    if (!req.srcAudioWavBytes.empty())
        parts.push_back({"src_audio", req.srcAudioFilename, "audio/wav", req.srcAudioWavBytes});

    const auto body = buildMultipartBody(parts, boundary);
    int status = 0;
    const auto resp = perform("POST", "/release_task", body,
                              buildMultipartContentTypeHeader(boundary), status);
    out.httpStatus = status;
    out.rawBody.assign(resp.begin(), resp.end());
    if (status >= 200 && status < 300) {
        out.taskId = extractJsonString(out.rawBody, "task_id");
        if (out.taskId.empty()) out.taskId = extractJsonString(out.rawBody, "id");
        out.ok = !out.taskId.empty();
    }
    return out;
}

QueryResultResponse AceStepLocalBridge::pollQueryResult(const std::string& taskId) {
    QueryResultResponse out{};
    const std::string json = "{\"task_id_list\":[\"" + taskId + "\"]}";
    int status = 0;
    const auto resp = perform("POST", "/query_result",
                              std::vector<std::uint8_t>(json.begin(), json.end()),
                              "application/json", status);
    out.httpStatus = status;
    out.rawBody.assign(resp.begin(), resp.end());
    if (status < 200 || status >= 300) return out;

    // data: [{"task_id": "...", "status": 0|1|2, "result": "<JSON string>"}]
    // 0 = queued/running, 1 = succeeded, 2 = failed.
    const int st = static_cast<int>(extractJsonNumber(out.rawBody, "status", -1.0f));
    out.progress01 = extractJsonNumber(out.rawBody, "progress", 0.0f);
    const std::string result = extractJsonString(out.rawBody, "result");   // unescaped
    out.stemAudioServerPath = extractJsonString(result, "file");
    out.completed = (st == 1) && !out.stemAudioServerPath.empty();
    out.failed    = (st == 2);
    out.ok = true;
    return out;
}

std::vector<std::uint8_t> AceStepLocalBridge::downloadAudio(const std::string& serverPath) {
    int status = 0;
    // The result's "file" is already the download URL; a bare server path
    // is wrapped in /v1/audio?path=.
    const std::string path = serverPath.rfind("/v1/audio", 0) == 0
        ? serverPath : "/v1/audio?path=" + urlEncode(serverPath);
    const auto resp = perform("GET", path, {}, "", status);
    if (status >= 200 && status < 300) return resp;
    return {};
}

} // namespace hem::ai
