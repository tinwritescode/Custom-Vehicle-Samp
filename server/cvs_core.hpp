#pragma once

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define closesocket close
#define SD_BOTH SHUT_RDWR
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "sdk/amx/amx.h"

namespace cvs {

// Custom model ID range: 20001..30000 (upstream CVS) + 30001..35000 (GTAVLC vehicle skins).
static constexpr int CVS_MIN_CUSTOM_ID = 20001;
static constexpr int CVS_MAX_CUSTOM_ID = 35000;

// Hard asset size ceilings matching protocol.json CVS_MAX_ASSET_BYTES (32 MB) so malformed/unbounded
// files cannot OOM the server or clients; oversized desktop-only assets log a diagnostic warning.
static constexpr size_t CVS_MAX_DFF_BYTES = 32u * 1024u * 1024u;
static constexpr size_t CVS_MAX_TXD_BYTES = 16u * 1024u * 1024u;
static constexpr size_t CVS_MAX_IFP_BYTES = 4u * 1024u * 1024u;
static constexpr size_t CVS_WARN_DFF_BYTES = 8u * 1024u * 1024u;
static constexpr size_t CVS_WARN_TXD_BYTES = 4u * 1024u * 1024u;
static constexpr size_t CVS_MAX_INI_BYTES = 64u * 1024u;

// Bound concurrent HTTP workers to prevent FD/RAM exhaustion and join cleanly on component unload.
static constexpr size_t CVS_MAX_ACTIVE_HANDLERS = 32;
static constexpr int CVS_RECV_TIMEOUT_SEC = 8;
static constexpr int CVS_SEND_TIMEOUT_SEC = 30;

inline bool IsValidCustomId(int id) {
    return id >= CVS_MIN_CUSTOM_ID && id <= CVS_MAX_CUSTOM_ID;
}

using LogFn = void (*)(const char* msg);
using DefaultPortFn = int (*)();
using BindAddressFn = std::string (*)();

struct Model {
    int id = 0;
    int base = 0;
    std::string name;
    std::string dff;
    std::string txd;
    std::string ifp;
    std::shared_ptr<const std::string> dffData;
    std::shared_ptr<const std::string> txdData;
    std::shared_ptr<const std::string> ifpData;
    unsigned dffCrc = 0;
    unsigned txdCrc = 0;
    unsigned ifpCrc = 0;
    float hlX = 0.0f, hlY = 0.0f, hlZ = 0.0f;
    float tlX = 0.0f, tlY = 0.0f, tlZ = 0.0f;
    float fwY = 0.0f, fwZ = 0.0f, rwY = 0.0f, rwZ = 0.0f;
};

struct PlayerProgress {
    int phase = 0;
    int done = 0;
    int total = 0;
    float kbps = 0.0f;
    std::string rows;
    bool notifiedDone = false;
};

struct Veh {
    int custom = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

static std::mutex g_mu;
static std::map<int, Model> g_models;
static std::map<int, Veh> g_vehicles;
static std::map<std::string, PlayerProgress> g_progress;
static std::map<std::string, bool> g_connectedPlayers;
static std::map<std::string, int> g_panelSeq;
static std::atomic<bool> g_run{false};
static SOCKET g_listen = INVALID_SOCKET;
static int g_listenPort = 0;
static std::string g_listenBind;
static std::thread g_thread;
static bool g_wsa = false;

static LogFn g_logFn = nullptr;
static DefaultPortFn g_defaultPortFn = nullptr;
static BindAddressFn g_bindAddrFn = nullptr;

inline void SetLogCallback(LogFn fn) { g_logFn = fn; }
inline void SetDefaultPortCallback(DefaultPortFn fn) { g_defaultPortFn = fn; }
inline void SetBindAddressCallback(BindAddressFn fn) { g_bindAddrFn = fn; }

inline void Log(const char* fmt, ...) {
    if (!g_logFn) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    g_logFn(buf);
}

static unsigned Crc32(const std::string& s) {
    static unsigned table[256];
    static bool init = false;
    if (!init) {
        for (unsigned i = 0; i < 256; ++i) {
            unsigned c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    unsigned c = 0xFFFFFFFFu;
    for (unsigned char ch : s) c = table[(c ^ ch) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static bool SafeName(const std::string& s) {
    if (s.empty() || !isalnum((unsigned char)s.front()) || s.size() > 64 || s.find("..") != std::string::npos) return false;
    for (char c : s) {
        if (!(isalnum((unsigned char)c) || c == '_' || c == '-' || c == '.')) return false;
    }
    return true;
}

static bool ReadFileAll(const std::string& path, std::string& out, size_t maxBytes = CVS_MAX_DFF_BYTES, bool* tooLarge = nullptr) {
    if (tooLarge) *tooLarge = false;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[65536];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        if (maxBytes > 0 && out.size() + n > maxBytes) {
            if (tooLarge) *tooLarge = true;
            out.clear();
            fclose(f);
            return false;
        }
        out.append(buf, n);
    }
    bool ok = !ferror(f) && !out.empty();
    fclose(f);
    return ok;
}

static std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back((char)tolower(c));
    return out;
}

static std::string ExtractHeader(const std::string& req, size_t hdrEnd, const char* headerName) {
    std::string needle = "\r\n" + ToLowerAscii(headerName) + ":";
    std::string lowerHdr = ToLowerAscii(req.substr(0, hdrEnd));
    size_t pos = lowerHdr.find(needle);
    if (pos == std::string::npos) return "";
    size_t valStart = pos + needle.size();
    while (valStart < hdrEnd && (req[valStart] == ' ' || req[valStart] == '\t')) valStart++;
    size_t valEnd = req.find("\r\n", valStart);
    if (valEnd == std::string::npos || valEnd > hdrEnd) valEnd = hdrEnd;
    while (valEnd > valStart && (req[valEnd - 1] == ' ' || req[valEnd - 1] == '\t')) valEnd--;
    return req.substr(valStart, valEnd - valStart);
}

static std::string ExtractQueryParam(const std::string& query, const char* key) {
    if (query.empty()) return "";
    std::string k = std::string(key) + "=";
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        size_t end = (amp == std::string::npos) ? query.size() : amp;
        if (end - pos >= k.size() && query.compare(pos, k.size(), k) == 0) {
            return query.substr(pos + k.size(), end - (pos + k.size()));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

static bool IsMobileUserAgent(const std::string& ua) {
    if (ua.empty()) return false;
    std::string l = ToLowerAscii(ua);
    return l.find("iphone") != std::string::npos
        || l.find("ipad") != std::string::npos
        || l.find("ipod") != std::string::npos
        || l.find("android") != std::string::npos
        || l.find("mobile") != std::string::npos
        || l.find("crios") != std::string::npos
        || l.find("fxios") != std::string::npos
        || l.find("edgios") != std::string::npos
        || l.find("cfnetwork") != std::string::npos;
}

// Parses RFC 9110 single byte-range header ("bytes=start-end", "bytes=start-", "bytes=-suffix").
// Returns: 0 = no valid range header, 1 = valid satisfiable range, -1 = unsatisfiable (416).
static int ParseByteRange(const std::string& rangeHdr, size_t totalSize, size_t& outStart, size_t& outEnd) {
    if (rangeHdr.empty()) return 0;
    std::string l = ToLowerAscii(rangeHdr);
    if (l.compare(0, 6, "bytes=") != 0) return 0;
    std::string spec = l.substr(6);
    if (spec.find(',') != std::string::npos) return 0; // multi-range not needed; serve full 200
    size_t dash = spec.find('-');
    if (dash == std::string::npos) return 0;
    if (totalSize == 0) return -1;
    std::string left = spec.substr(0, dash);
    std::string right = spec.substr(dash + 1);
    auto isAllDigits = [](const std::string& s) {
        if (s.empty()) return false;
        for (unsigned char c : s) {
            if (!isdigit(c)) return false;
        }
        return true;
    };
    if (left.empty()) {
        if (!isAllDigits(right)) return 0;
        unsigned long long suffix = strtoull(right.c_str(), nullptr, 10);
        if (suffix == 0) return -1;
        outEnd = totalSize - 1;
        outStart = (suffix >= totalSize) ? 0 : (totalSize - (size_t)suffix);
        return 1;
    }
    if (!isAllDigits(left)) return 0;
    unsigned long long sVal = strtoull(left.c_str(), nullptr, 10);
    if (sVal >= totalSize) return -1;
    outStart = (size_t)sVal;
    if (right.empty()) {
        outEnd = totalSize - 1;
        return 1;
    }
    if (!isAllDigits(right)) return 0;
    unsigned long long eVal = strtoull(right.c_str(), nullptr, 10);
    if (eVal < sVal) return -1;
    outEnd = (eVal >= totalSize) ? (totalSize - 1) : (size_t)eVal;
    return 1;
}

static std::string GetStr(AMX* amx, cell param) {
    cell* addr = nullptr;
    int len = 0;
    if (amx_GetAddr(amx, param, &addr) != AMX_ERR_NONE || !addr) return "";
    amx_StrLen(addr, &len);
    std::string out;
    if (len > 0 && len < 256) {
        out.resize(len + 1);
        amx_GetString(&out[0], addr, 0, len + 1);
        out.resize(len);
    }
    return out;
}

static bool SendAll(SOCKET s, const char* d, size_t n) {
    while (n > 0) {
        int chunk = (int)std::min<size_t>(n, 65536u);
        int r = send(s, d, chunk, MSG_NOSIGNAL);
        if (r < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return false;
        }
        if (r == 0) return false;
        d += r;
        n -= (size_t)r;
    }
    return true;
}

static const char* ReasonPhrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 206: return "Partial Content";
        case 304: return "Not Modified";
        case 404: return "Not Found";
        case 416: return "Range Not Satisfiable";
        case 503: return "Service Unavailable";
        default:  return "Error";
    }
}

static void Respond(SOCKET s, int code, const char* type, const char* body, size_t bodyLen, const char* extraHeaders = "", bool headOnly = false) {
    char head[512];
    int n = 0;
    if (code == 304) {
        n = snprintf(head, sizeof head,
            "HTTP/1.1 304 Not Modified\r\n%sConnection: close\r\n\r\n",
            extraHeaders ? extraHeaders : "");
    } else {
        n = snprintf(head, sizeof head,
            "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n%sConnection: close\r\n\r\n",
            code, ReasonPhrase(code), type, (unsigned)bodyLen, extraHeaders ? extraHeaders : "");
    }
    if (n <= 0 || (size_t)n >= sizeof head) return;
    if (SendAll(s, head, (size_t)n) && !headOnly && code != 304 && body && bodyLen > 0) {
        SendAll(s, body, bodyLen);
    }
}

static void Respond(SOCKET s, int code, const char* type, const std::string& body, const char* extraHeaders = "", bool headOnly = false) {
    Respond(s, code, type, body.data(), body.size(), extraHeaders, headOnly);
}

static std::string BuildManifest(size_t maxCombinedBytes = 0) {
    std::string out;
    char line[768];
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& kv : g_models) {
        const Model& m = kv.second;
        size_t dffSz = m.dffData ? m.dffData->size() : 0;
        size_t txdSz = m.txdData ? m.txdData->size() : 0;
        size_t ifpSz = m.ifpData ? m.ifpData->size() : 0;
        if (maxCombinedBytes > 0 && (dffSz + txdSz) > maxCombinedBytes) continue;
        snprintf(line, sizeof line,
                 "M|%d|%d|%s|%s|%u|%u|%u|%u|%s|%u|%u|%.3f|%.3f|%.3f|%.3f|%.3f|%.3f|%.3f|%.3f|%.3f|%.3f\n",
                 m.id, m.base, m.dff.c_str(), m.txd.c_str(),
                 (unsigned)dffSz, (unsigned)txdSz, m.dffCrc, m.txdCrc,
                 m.ifp.c_str(), (unsigned)ifpSz, m.ifpCrc,
                 m.hlX, m.hlY, m.hlZ, m.tlX, m.tlY, m.tlZ, m.fwY, m.fwZ, m.rwY, m.rwZ);
        out += line;
    }
    return out;
}

static std::string BuildVehicles(const std::string& pname) {
    std::string out;
    char line[160];
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& kv : g_vehicles) {
        snprintf(line, sizeof line, "V|%d|%d|%.2f|%.2f|%.2f\n", kv.first, kv.second.custom,
                 kv.second.x, kv.second.y, kv.second.z);
        out += line;
    }
    if (!pname.empty()) {
        auto it = g_panelSeq.find(pname);
        if (it != g_panelSeq.end()) {
            snprintf(line, sizeof line, "T|%d\n", it->second);
            out += line;
        }
    }
    return out;
}

static bool FindFile(const std::string& name, std::shared_ptr<const std::string>& data, unsigned& crc) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& kv : g_models) {
        if (kv.second.dff == name && kv.second.dffData) { data = kv.second.dffData; crc = kv.second.dffCrc; return true; }
        if (kv.second.txd == name && kv.second.txdData) { data = kv.second.txdData; crc = kv.second.txdCrc; return true; }
        if (kv.second.ifp == name && kv.second.ifpData) { data = kv.second.ifpData; crc = kv.second.ifpCrc; return true; }
    }
    return false;
}

static std::string DecodeUrlComponent(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()
            && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
            out += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

static std::string PlayerName(const std::string& path) {
    size_t q = path.find('?');
    if (q == std::string::npos) return {};
    return DecodeUrlComponent(ExtractQueryParam(path.substr(q + 1), "n"));
}

static void HandleProgress(const std::string& req, const std::string& body) {
    std::string pname = PlayerName(req);
    if (pname.empty() || pname.size() > 32) return;

    PlayerProgress pr;
    size_t nl = body.find('\n');
    std::string header = (nl == std::string::npos) ? body : body.substr(0, nl);
    sscanf(header.c_str(), "%d|%d|%d|%f", &pr.phase, &pr.done, &pr.total, &pr.kbps);
    if (pr.phase == 0) {
        size_t qp = req.find("&phase=");
        if (qp != std::string::npos) pr.phase = atoi(req.c_str() + qp + 7);
    }
    if (nl != std::string::npos) pr.rows = body.substr(nl + 1);

    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_connectedPlayers.count(pname)) return;
    pr.notifiedDone = false;
    g_progress[pname] = std::move(pr);
}

static void Handle(SOCKET c) {
#ifdef _WIN32
    DWORD rcvTo = (DWORD)(CVS_RECV_TIMEOUT_SEC * 1000);
    DWORD sndTo = (DWORD)(CVS_SEND_TIMEOUT_SEC * 1000);
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcvTo, sizeof rcvTo);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sndTo, sizeof sndTo);
#else
    timeval rcvTo{CVS_RECV_TIMEOUT_SEC, 0};
    timeval sndTo{CVS_SEND_TIMEOUT_SEC, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rcvTo, sizeof rcvTo);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &sndTo, sizeof sndTo);
#endif
    char buf[8192];
    int n = recv(c, buf, sizeof buf - 1, 0);
    if (n > 0) {
        buf[n] = 0;
        std::string req(buf, (size_t)n);
        while (req.size() < sizeof buf && req.find("\r\n\r\n") == std::string::npos) {
            n = recv(c, buf, sizeof buf - 1, 0);
            if (n <= 0) break;
            req.append(buf, (size_t)n);
        }
        size_t hdrEnd = req.find("\r\n\r\n");
        size_t hdrBound = (hdrEnd == std::string::npos) ? req.size() : hdrEnd;
        std::string method, path;
        size_t sp1 = req.find(' ');
        if (sp1 != std::string::npos) {
            method = req.substr(0, sp1);
            size_t sp2 = req.find(' ', sp1 + 1);
            if (sp2 != std::string::npos) path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        }
        std::string route = path;
        std::string query;
        size_t qpos = path.find('?');
        if (qpos != std::string::npos) {
            route = path.substr(0, qpos);
            query = path.substr(qpos + 1);
        }
        bool isGet = (method == "GET");
        bool isHead = (method == "HEAD");
        if ((isGet || isHead) && route == "/manifest") {
            // Match gtavlc-web /cvs/manifest policy: iOS/mobile clients receive an empty manifest unless
            // ?cvs=1 or ?force=1 is explicitly set, preventing desktop multi-MB DFF/TXD OOM on mobile.
            std::string tier = ToLowerAscii(ExtractQueryParam(query, "tier"));
            std::string force = ExtractQueryParam(query, "force");
            std::string cvsOpt = ExtractQueryParam(query, "cvs");
            std::string ua = ExtractHeader(req, hdrBound, "User-Agent");
            bool bypassMobile = (cvsOpt == "1" || force == "1");
            bool blockMobile = !bypassMobile && (tier == "ios" || tier == "mobile" || IsMobileUserAgent(ua));
            if (blockMobile) {
                Respond(c, 200, "text/plain", "", 0, "Cache-Control: no-store\r\nVary: User-Agent\r\n", isHead);
            } else {
                size_t maxCombined = 0;
                std::string maxParam = ExtractQueryParam(query, "max_bytes");
                if (!maxParam.empty()) {
                    unsigned long long parsed = strtoull(maxParam.c_str(), nullptr, 10);
                    if (parsed > 0) maxCombined = (size_t)parsed;
                }
                std::string body = BuildManifest(maxCombined);
                Respond(c, 200, "text/plain", body, "Cache-Control: no-cache\r\nVary: User-Agent\r\n", isHead);
            }
        } else if (isGet && route == "/connect") {
            std::string pname = PlayerName(path);
            bool ready = false;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                ready = !pname.empty() && g_connectedPlayers.count(pname) > 0;
            }
            Respond(c, 200, "text/plain", ready ? "1" : "0");
        } else if (isGet && route == "/vehicles") {
            std::string pname = PlayerName(path);
            Respond(c, 200, "text/plain", BuildVehicles(pname));
        } else if ((isGet || isHead) && route.compare(0, 7, "/files/") == 0) {
            std::string name = route.substr(7);
            std::shared_ptr<const std::string> data;
            unsigned crc = 0;
            if (SafeName(name) && FindFile(name, data, crc) && data) {
                char etag[24];
                snprintf(etag, sizeof etag, "\"%08x\"", crc);
                std::string inm = ExtractHeader(req, hdrBound, "If-None-Match");
                char commonHdr[256];
                snprintf(commonHdr, sizeof commonHdr,
                    "Accept-Ranges: bytes\r\nCache-Control: public, max-age=31536000, immutable\r\nETag: %s\r\n",
                    etag);
                if (!inm.empty() && (inm == etag || inm == "*" || inm == std::string("W/") + etag)) {
                    Respond(c, 304, "application/octet-stream", "", 0, commonHdr, true);
                } else {
                    std::string rangeHdr = ExtractHeader(req, hdrBound, "Range");
                    size_t rStart = 0, rEnd = 0;
                    int rStatus = ParseByteRange(rangeHdr, data->size(), rStart, rEnd);
                    if (rStatus == -1) {
                        char errHdr[320];
                        snprintf(errHdr, sizeof errHdr, "%sContent-Range: bytes */%u\r\n", commonHdr, (unsigned)data->size());
                        Respond(c, 416, "text/plain", "", 0, errHdr, true);
                    } else if (rStatus == 1) {
                        size_t sliceLen = rEnd - rStart + 1;
                        char rangeRespHdr[320];
                        snprintf(rangeRespHdr, sizeof rangeRespHdr, "%sContent-Range: bytes %u-%u/%u\r\n",
                            commonHdr, (unsigned)rStart, (unsigned)rEnd, (unsigned)data->size());
                        Respond(c, 206, "application/octet-stream", data->data() + rStart, sliceLen, rangeRespHdr, isHead);
                    } else {
                        Respond(c, 200, "application/octet-stream", data->data(), data->size(), commonHdr, isHead);
                    }
                }
            } else {
                Respond(c, 404, "text/plain", "", 0, "", isHead);
            }
        } else if (method == "POST" && route == "/progress") {
            if (hdrEnd != std::string::npos) {
                size_t cl = 0;
                std::string clVal = ExtractHeader(req, hdrEnd, "Content-Length");
                if (!clVal.empty()) {
                    cl = (size_t)atoi(clVal.c_str());
                    if (cl > 65536) cl = 65536;
                }
                while (req.size() < hdrEnd + 4 + cl) {
                    int m = recv(c, buf, sizeof buf - 1, 0);
                    if (m <= 0) break;
                    req.append(buf, (size_t)m);
                }
            }
            std::string body = (hdrEnd != std::string::npos) ? req.substr(hdrEnd + 4) : "";
            HandleProgress(path, body);
            Respond(c, 200, "text/plain", "OK");
        } else {
            Respond(c, 404, "text/plain", "", 0, "", isHead);
        }
    }
    shutdown(c, SD_BOTH);
    closesocket(c);
}

static void AcceptLoop() {
    // Join all in-flight responses before unloading the component and bound concurrent handlers.
    std::vector<std::future<void>> workers;
    while (g_run) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(g_listen, &fds);
        timeval tv{0, 300000};
        int r = select((int)g_listen + 1, &fds, nullptr, nullptr, &tv);
        if (r <= 0) continue;
        SOCKET c = accept(g_listen, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->wait_for(std::chrono::seconds(0)) == std::future_status::ready) it = workers.erase(it);
            else ++it;
        }
        if (workers.size() >= CVS_MAX_ACTIVE_HANDLERS) {
            Respond(c, 503, "text/plain", "Busy");
            shutdown(c, SD_BOTH);
            closesocket(c);
            continue;
        }
        try {
            workers.emplace_back(std::async(std::launch::async, Handle, c));
        } catch (...) {
            Respond(c, 503, "text/plain", "Busy");
            shutdown(c, SD_BOTH);
            closesocket(c);
        }
    }
}

inline void StopServer() {
    if (!g_run) return;
    g_run = false;
    if (g_thread.joinable()) g_thread.join();
    if (g_listen != INVALID_SOCKET) closesocket(g_listen);
    g_listen = INVALID_SOCKET;
    g_listenPort = 0;
    g_listenBind.clear();
#ifdef _WIN32
    if (g_wsa) WSACleanup();
    g_wsa = false;
#endif
}

inline bool StartServer(int port, const std::string& bindIp = "") {
    if (g_run) {
        if (g_listenPort == port && g_listenBind == bindIp) return true;
        StopServer();
    }
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    g_wsa = true;
#endif
    g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_listen == INVALID_SOCKET) {
#ifdef _WIN32
        if (g_wsa) { WSACleanup(); g_wsa = false; }
#endif
        return false;
    }
    int yes = 1;
    setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (!bindIp.empty()) {
        unsigned long addr = inet_addr(bindIp.c_str());
        if (addr != INADDR_NONE) {
            a.sin_addr.s_addr = addr;
        }
    }
    a.sin_port = htons((unsigned short)port);
    if (bind(g_listen, (sockaddr*)&a, sizeof a) != 0 || listen(g_listen, 64) != 0) {
        closesocket(g_listen);
        g_listen = INVALID_SOCKET;
#ifdef _WIN32
        if (g_wsa) { WSACleanup(); g_wsa = false; }
#endif
        return false;
    }
    g_listenPort = port;
    g_listenBind = bindIp;
    g_run = true;
    g_thread = std::thread(AcceptLoop);
    return true;
}

inline void ClearAll() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_models.clear();
    g_vehicles.clear();
    g_progress.clear();
    g_connectedPlayers.clear();
    g_panelSeq.clear();
}

inline void ResetGameMode() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_models.clear();
    g_vehicles.clear();
}

inline void ClearVehicle(int vid) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_vehicles.erase(vid);
}

inline void UpdateVehiclePos(int vid, float x, float y, float z) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_vehicles.find(vid);
    if (it != g_vehicles.end()) {
        it->second.x = x;
        it->second.y = y;
        it->second.z = z;
    }
}

inline std::vector<int> GetTrackedVehicleIds() {
    std::vector<int> ids;
    std::lock_guard<std::mutex> lk(g_mu);
    ids.reserve(g_vehicles.size());
    for (const auto& kv : g_vehicles) ids.push_back(kv.first);
    return ids;
}

inline void ClearPlayer(const std::string& pname) {
    if (pname.empty()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    g_connectedPlayers.erase(pname);
    g_progress.erase(pname);
    g_panelSeq.erase(pname);
}

static cell AMX_NATIVE_CALL n_CVS_Init(AMX* amx, cell* p) {
    (void)amx;
    int port = (p[0] >= (cell)sizeof(cell)) ? (int)p[1] : 0;
    if (port <= 0 && g_defaultPortFn) port = g_defaultPortFn();
    if (port < 1 || port > 65535) return 0;
    std::string bindIp = g_bindAddrFn ? g_bindAddrFn() : std::string();
    bool ok = StartServer(port, bindIp);
    size_t modelCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        modelCount = g_models.size();
    }
    if (ok) {
        if (!bindIp.empty())
            Log(" [CVS] File server listening on %s:%d TCP (%u models)", bindIp.c_str(), port, (unsigned)modelCount);
        else
            Log(" [CVS] File server listening on TCP port %d (%u models)", port, (unsigned)modelCount);
    } else {
        Log(" [CVS] Failed to start file server on TCP port %d", port);
    }
    return ok ? 1 : 0;
}

static cell AMX_NATIVE_CALL n_CVS_AddModel(AMX* amx, cell* p) {
    int id = (int)p[1];
    int base = (int)p[2];
    std::string dff = GetStr(amx, p[3]);
    std::string txd = GetStr(amx, p[4]);
    if (!IsValidCustomId(id) || base < 400 || base > 611) return 0;
    if (!SafeName(dff) || !SafeName(txd) || dff == txd) return 0;
    Model m;
    m.id = id;
    m.base = base;
    m.dff = dff;
    m.txd = txd;
    std::string dffBuf, txdBuf;
    bool dffTooBig = false, txdTooBig = false;
    if (!ReadFileAll("models/" + dff, dffBuf, CVS_MAX_DFF_BYTES, &dffTooBig)
        || !ReadFileAll("models/" + txd, txdBuf, CVS_MAX_TXD_BYTES, &txdTooBig)) {
        if (dffTooBig || txdTooBig) {
            Log(" [CVS] Model %d rejected, asset exceeds safety limit (max DFF=%uMB, TXD=%uMB): %s / %s",
                id, (unsigned)(CVS_MAX_DFF_BYTES / (1024u * 1024u)), (unsigned)(CVS_MAX_TXD_BYTES / (1024u * 1024u)),
                dff.c_str(), txd.c_str());
        } else {
            Log(" [CVS] Model %d skipped, file not found in models/: %s / %s", id, dff.c_str(), txd.c_str());
        }
        return 0;
    }
    if (dffBuf.size() > CVS_WARN_DFF_BYTES || txdBuf.size() > CVS_WARN_TXD_BYTES) {
        Log(" [CVS] Warning: model %d is oversized for mobile/iOS (DFF=%.2fMB, TXD=%.2fMB); served to desktop only",
            id, (double)dffBuf.size() / 1048576.0, (double)txdBuf.size() / 1048576.0);
    }
    m.dffCrc = Crc32(dffBuf);
    m.txdCrc = Crc32(txdBuf);
    m.dffData = std::make_shared<std::string>(std::move(dffBuf));
    m.txdData = std::make_shared<std::string>(std::move(txdBuf));
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_models.count(id)) return 0;
    g_models[id] = std::move(m);
    return 1;
}

static cell AMX_NATIVE_CALL n_CVS_GetBase(AMX* amx, cell* p) {
    (void)amx;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_models.find((int)p[1]);
    return it == g_models.end() ? 0 : it->second.base;
}

static cell AMX_NATIVE_CALL n_CVS_ModelCount(AMX* amx, cell* p) {
    (void)amx;
    (void)p;
    std::lock_guard<std::mutex> lk(g_mu);
    return (cell)g_models.size();
}

static cell AMX_NATIVE_CALL n_CVS_SetVehicle(AMX* amx, cell* p) {
    (void)amx;
    int vid = (int)p[1];
    int custom = (int)p[2];
    if (vid < 1 || vid > 2000) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_models.count(custom)) return 0;
    Veh v{custom, 0.0f, 0.0f, 0.0f};
    auto it = g_vehicles.find(vid);
    if (it != g_vehicles.end()) { v.x = it->second.x; v.y = it->second.y; v.z = it->second.z; }
    g_vehicles[vid] = v;
    return 1;
}

static cell AMX_NATIVE_CALL n_CVS_UpdateVehicle(AMX* amx, cell* p) {
    (void)amx;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_vehicles.find((int)p[1]);
    if (it == g_vehicles.end()) return 0;
    it->second.x = amx_ctof(p[2]);
    it->second.y = amx_ctof(p[3]);
    it->second.z = amx_ctof(p[4]);
    return 1;
}

static cell AMX_NATIVE_CALL n_CVS_ClearVehicle(AMX* amx, cell* p) {
    (void)amx;
    std::lock_guard<std::mutex> lk(g_mu);
    return g_vehicles.erase((int)p[1]) ? 1 : 0;
}

static cell AMX_NATIVE_CALL n_CVS_SetModelAnim(AMX* amx, cell* p) {
    int id = (int)p[1];
    std::string ifp = GetStr(amx, p[2]);
    if (!SafeName(ifp)) return 0;
    std::string data;
    bool tooBig = false;
    if (!ReadFileAll("models/" + ifp, data, CVS_MAX_IFP_BYTES, &tooBig)) {
        Log(" [CVS] Anim %d skipped (%s): %s", id, tooBig ? "exceeds size limit" : "file not found in models/", ifp.c_str());
        return 0;
    }
    unsigned crc = Crc32(data);
    auto shared = std::make_shared<std::string>(std::move(data));
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_models.find(id);
    if (it == g_models.end()) return 0;
    it->second.ifp = ifp;
    it->second.ifpData = std::move(shared);
    it->second.ifpCrc = crc;
    return 1;
}

static std::string TrimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool LoadModelFromIni(int id, const std::string& dir, Model& m) {
    std::string ini;
    if (!ReadFileAll(dir + "/model.ini", ini, CVS_MAX_INI_BYTES)) return false;
    m = Model{};
    m.id = id;
    std::string sec;
    size_t pos = 0;
    while (pos < ini.size()) {
        size_t nl = ini.find('\n', pos);
        std::string line = TrimStr(nl == std::string::npos ? ini.substr(pos) : ini.substr(pos, nl - pos));
        pos = (nl == std::string::npos) ? ini.size() : nl + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            sec = TrimStr(line.substr(1, line.size() - 2));
            for (char& c : sec) c = (char)tolower((unsigned char)c);
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = TrimStr(line.substr(0, eq));
        std::string v = TrimStr(line.substr(eq + 1));
        for (char& c : k) c = (char)tolower((unsigned char)c);
        if (sec == "model") {
            if (k == "name") m.name = v;
            else if (k == "visualbase" || k == "base") m.base = atoi(v.c_str());
            else if (k == "dff") m.dff = v;
            else if (k == "txd") m.txd = v;
            else if (k == "ifp") m.ifp = v;
        } else if (sec == "lighting") {
            if (k == "headlightoffsetx") m.hlX = (float)atof(v.c_str());
            else if (k == "headlightoffsety") m.hlY = (float)atof(v.c_str());
            else if (k == "headlightoffsetz") m.hlZ = (float)atof(v.c_str());
            else if (k == "taillightoffsetx") m.tlX = (float)atof(v.c_str());
            else if (k == "taillightoffsety") m.tlY = (float)atof(v.c_str());
            else if (k == "taillightoffsetz") m.tlZ = (float)atof(v.c_str());
        } else if (sec == "offsets") {
            if (k == "frontwheeloffsety") m.fwY = (float)atof(v.c_str());
            else if (k == "frontwheeloffsetz") m.fwZ = (float)atof(v.c_str());
            else if (k == "rearwheeloffsety") m.rwY = (float)atof(v.c_str());
            else if (k == "rearwheeloffsetz") m.rwZ = (float)atof(v.c_str());
        }
    }
    if (!IsValidCustomId(m.id) || m.base < 400 || m.base > 611) return false;
    if (!SafeName(m.dff) || !SafeName(m.txd) || m.dff == m.txd) return false;
    std::string dffBuf, txdBuf;
    bool dffTooBig = false, txdTooBig = false;
    if (!ReadFileAll(dir + "/" + m.dff, dffBuf, CVS_MAX_DFF_BYTES, &dffTooBig)
        || !ReadFileAll(dir + "/" + m.txd, txdBuf, CVS_MAX_TXD_BYTES, &txdTooBig)) {
        if (dffTooBig || txdTooBig) {
            Log(" [CVS] Model %d rejected in %s, asset exceeds safety limit (max DFF=%uMB, TXD=%uMB): %s / %s",
                id, dir.c_str(), (unsigned)(CVS_MAX_DFF_BYTES / (1024u * 1024u)),
                (unsigned)(CVS_MAX_TXD_BYTES / (1024u * 1024u)), m.dff.c_str(), m.txd.c_str());
        } else {
            Log(" [CVS] Model %d skipped, file not found in %s: %s / %s", id, dir.c_str(), m.dff.c_str(), m.txd.c_str());
        }
        return false;
    }
    if (dffBuf.size() > CVS_WARN_DFF_BYTES || txdBuf.size() > CVS_WARN_TXD_BYTES) {
        Log(" [CVS] Warning: model %d (%s) is oversized for mobile/iOS (DFF=%.2fMB, TXD=%.2fMB); served to desktop only",
            id, dir.c_str(), (double)dffBuf.size() / 1048576.0, (double)txdBuf.size() / 1048576.0);
    }
    m.dffCrc = Crc32(dffBuf);
    m.txdCrc = Crc32(txdBuf);
    m.dffData = std::make_shared<std::string>(std::move(dffBuf));
    m.txdData = std::make_shared<std::string>(std::move(txdBuf));
    if (!m.ifp.empty() && SafeName(m.ifp)) {
        std::string ifpBuf;
        if (ReadFileAll(dir + "/" + m.ifp, ifpBuf, CVS_MAX_IFP_BYTES)) {
            m.ifpCrc = Crc32(ifpBuf);
            m.ifpData = std::make_shared<std::string>(std::move(ifpBuf));
        } else {
            m.ifp.clear();
        }
    }
    return true;
}

static cell AMX_NATIVE_CALL n_CVS_LoadModels(AMX* amx, cell* p) {
    (void)amx;
    (void)p;
    int loaded = 0;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("models\\*", &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.') continue;
        int id = atoi(fd.cFileName);
        if (!IsValidCustomId(id)) continue;
        Model m;
        if (!LoadModelFromIni(id, std::string("models/") + fd.cFileName, m)) continue;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_models.count(id)) {
            g_models[id] = std::move(m);
            loaded++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir("models");
    if (!d) return 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        std::string dir = std::string("models/") + ent->d_name;
        struct stat st{};
        if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        int id = atoi(ent->d_name);
        if (!IsValidCustomId(id)) continue;
        Model m;
        if (!LoadModelFromIni(id, dir, m)) continue;
        std::lock_guard<std::mutex> lk(g_mu);
        if (!g_models.count(id)) {
            g_models[id] = std::move(m);
            loaded++;
        }
    }
    closedir(d);
#endif
    return loaded;
}

static cell AMX_NATIVE_CALL n_CVS_BeginDownload(AMX* amx, cell* p) {
    std::string pname = GetStr(amx, p[1]);
    if (pname.empty()) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    g_connectedPlayers[pname] = true;
    g_progress.erase(pname);
    return 1;
}

static cell AMX_NATIVE_CALL n_CVS_EndDownload(AMX* amx, cell* p) {
    std::string pname = GetStr(amx, p[1]);
    if (pname.empty()) return 0;
    ClearPlayer(pname);
    return 1;
}

static cell AMX_NATIVE_CALL n_CVS_ToggleModelsPanel(AMX* amx, cell* p) {
    std::string pname = GetStr(amx, p[1]);
    if (pname.empty()) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    g_panelSeq[pname] += 1;
    return 1;
}

// CVS_GetDownloadDialog(const playerName[], caption[], capLen, body[], bodyLen)
// returns: 0 = idle/cached, 1 = downloading, 2 = just finished
static cell AMX_NATIVE_CALL n_CVS_GetDownloadDialog(AMX* amx, cell* p) {
    std::string pname = GetStr(amx, p[1]);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_progress.find(pname);
    if (it == g_progress.end()) return 0;
    PlayerProgress& pr = it->second;
    if (pr.phase == 2) {
        char cap[128];
        snprintf(cap, sizeof cap, "CVS - Updating models.. [%d/%d] (%.2f KB/s)", pr.done, pr.total, pr.kbps);
        std::string body = "Type\tID\tProgress\n";
        body += pr.rows;
        cell* capAddr = nullptr;
        cell* bodyAddr = nullptr;
        amx_GetAddr(amx, p[2], &capAddr);
        amx_GetAddr(amx, p[4], &bodyAddr);
        if (capAddr && p[3] > 0) amx_SetString(capAddr, cap, 0, 0, (size_t)p[3]);
        if (bodyAddr && p[5] > 0) amx_SetString(bodyAddr, body.c_str(), 0, 0, (size_t)p[5]);
        return 1;
    }
    if ((pr.phase == 3 || pr.phase == 4) && !pr.notifiedDone) {
        pr.notifiedDone = true;
        return 2;
    }
    return 0;
}

inline const AMX_NATIVE_INFO* GetNatives() {
    static const AMX_NATIVE_INFO natives[] = {
        { "CVS_Init",              n_CVS_Init },
        { "CVS_AddModel",          n_CVS_AddModel },
        { "CVS_GetBase",           n_CVS_GetBase },
        { "CVS_ModelCount",        n_CVS_ModelCount },
        { "CVS_SetVehicle",        n_CVS_SetVehicle },
        { "CVS_UpdateVehicle",     n_CVS_UpdateVehicle },
        { "CVS_ClearVehicle",      n_CVS_ClearVehicle },
        { "CVS_SetModelAnim",      n_CVS_SetModelAnim },
        { "CVS_LoadModels",        n_CVS_LoadModels },
        { "CVS_GetDownloadDialog", n_CVS_GetDownloadDialog },
        { "CVS_BeginDownload",     n_CVS_BeginDownload },
        { "CVS_EndDownload",       n_CVS_EndDownload },
        { "CVS_ToggleModelsPanel", n_CVS_ToggleModelsPanel },
        { nullptr, nullptr }
    };
    return natives;
}

} // namespace cvs
