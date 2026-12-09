// HTTP front-end for the C++ water-hammer solver.
//
// Zero third-party dependencies: POSIX sockets + the small JSON toolkit in
// json.hpp.  Implements the original contract:
//   GET|POST /water-hammer        (closure_time, compliance) -> 513 samples
//   GET      /health
//   GET      /
// and the new checkpointable segmented API (all of these paths are aliases):
//   GET|POST /water-hammer/segment
//   GET|POST /water-hammer/segments
//   GET|POST /segment
//   GET|POST /segments
//
// The binary also serves as its own container health probe:
//   water-hammer-server --healthcheck [--port N]
// exits 0 when GET /health answers 200 with {"status":"ok"}.
#include "waterhammer.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr size_t MAX_HEADER_BYTES = 2u * 1024u * 1024u;
constexpr size_t MAX_BODY_BYTES = 8u * 1024u * 1024u;

std::atomic<bool> g_stop{false};

void onSignal(int) { g_stop.store(true); }

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out.push_back(' ');  // application/x-www-form-urlencoded
        } else if (c == '%' && i + 2 < s.size()) {
            auto hexVal = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int hi = hexVal(s[i + 1]);
            int lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back((char)(hi * 16 + lo));
                i += 2;
            } else {
                out.push_back(c);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::map<std::string, std::string> parseQuery(const std::string& q) {
    std::map<std::string, std::string> params;
    size_t start = 0;
    while (start <= q.size()) {
        size_t amp = q.find('&', start);
        std::string pair = q.substr(start, amp == std::string::npos
                                                  ? std::string::npos
                                                  : amp - start);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            std::string key = urlDecode(eq == std::string::npos ? pair
                                                                 : pair.substr(0, eq));
            std::string val = eq == std::string::npos
                                  ? std::string()
                                  : urlDecode(pair.substr(eq + 1));
            params[key] = val;
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return params;
}

struct HttpRequest {
    std::string method;
    std::string target;
    std::string path;
    std::string query;
    std::map<std::string, std::string> headers;
    std::string body;
};

// Read one HTTP request.  Returns false on connection/parse failure.
bool readRequest(int fd, HttpRequest& req) {
    std::string raw;
    raw.reserve(4096);
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
        char tmp[16384];
        ssize_t n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        raw.append(tmp, (size_t)n);
        headerEnd = raw.find("\r\n\r\n");
        if (raw.size() > MAX_HEADER_BYTES && headerEnd == std::string::npos)
            return false;
    }
    req.body.assign(raw, headerEnd + 4, std::string::npos);
    std::string head = raw.substr(0, headerEnd);

    std::istringstream iss(head);
    std::string requestLine;
    if (!std::getline(iss, requestLine)) return false;
    if (!requestLine.empty() && requestLine.back() == '\r')
        requestLine.pop_back();
    {
        std::istringstream rl(requestLine);
        rl >> req.method >> req.target;
        if (req.method.empty() || req.target.empty()) return false;
    }
    size_t qpos = req.target.find('?');
    if (qpos == std::string::npos) {
        req.path = req.target;
    } else {
        req.path = req.target.substr(0, qpos);
        req.query = req.target.substr(qpos + 1);
    }
    // Normalise path (no percent-decoding needed for our ASCII routes).
    while (!head.empty()) {
        std::string line;
        if (!std::getline(iss, line)) break;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::string val = line.substr(colon + 1);
        size_t p = 0;
        while (p < val.size() && (val[p] == ' ' || val[p] == '\t')) ++p;
        val.erase(0, p);
        for (char& c : key) c = (char)std::tolower((unsigned char)c);
        req.headers[key] = val;
    }

    long contentLength = 0;
    auto cl = req.headers.find("content-length");
    if (cl != req.headers.end()) {
        try {
            contentLength = std::stol(cl->second);
        } catch (...) {
            return false;
        }
        if (contentLength < 0 || (size_t)contentLength > MAX_BODY_BYTES)
            return false;
    }
    // Clients (e.g. some curl/requests configurations) may wait for 100
    // Continue before sending a body; acknowledge so the receive loop proceeds.
    auto expect = req.headers.find("expect");
    if (expect != req.headers.end() &&
        expect->second.find("100-continue") != std::string::npos) {
        const char* cont = "HTTP/1.1 100 Continue\r\n\r\n";
        ::send(fd, cont, std::strlen(cont), MSG_NOSIGNAL);
    }
    // Some clients send the body already in the first recv; req.body holds
    // whatever followed the header terminator.
    while ((long)req.body.size() < contentLength) {
        char tmp[16384];
        ssize_t n = ::recv(fd, tmp,
                           (size_t)(contentLength - (long)req.body.size()) <
                                   sizeof(tmp)
                               ? (size_t)(contentLength - (long)req.body.size())
                               : sizeof(tmp),
                           0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        req.body.append(tmp, (size_t)n);
    }
    if ((long)req.body.size() > contentLength)
        req.body.resize((size_t)contentLength);  // ignore pipelined extras
    return true;
}

std::string reasonPhrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 500: return "Internal Server Error";
        default: return "OK";
    }
}

void sendResponse(int fd, int status, const std::string& body,
                  const std::string& contentType = "application/json; charset=utf-8") {
    std::ostringstream h;
    h << "HTTP/1.1 " << status << ' ' << reasonPhrase(status) << "\r\n";
    h << "Content-Type: " << contentType << "\r\n";
    h << "Content-Length: " << body.size() << "\r\n";
    h << "Connection: close\r\n";
    h << "Access-Control-Allow-Origin: *\r\n";
    h << "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n";
    h << "Access-Control-Allow-Headers: Content-Type\r\n";
    h << "Server: water-hammer-cpp/1.0\r\n";
    h << "\r\n";
    std::string header = h.str();
    size_t off = 0;
    while (off < header.size()) {
        ssize_t n = ::send(fd, header.data() + off, header.size() - off,
                           MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
    off = 0;
    while (off < body.size()) {
        ssize_t n = ::send(fd, body.data() + off, body.size() - off,
                           MSG_NOSIGNAL);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

whjson::Value queryToJson(const std::map<std::string, std::string>& q) {
    whjson::Value o;
    o.type = whjson::Type::Object;
    for (const auto& kv : q) o.object[kv.first] = whjson::Value(kv.second);
    return o;
}

bool isSegmentPath(const std::string& p) {
    return p == "/water-hammer/segment" || p == "/water-hammer/segments" ||
           p == "/water-hammer/continue" || p == "/water-hammer/run-segment" ||
           p == "/water-hammer/segment-run" || p == "/segment" ||
           p == "/segments" || p == "/continue" ||
           p == "/api/water-hammer/segment" || p == "/api/segment";
}

std::string serviceInfoJson() {
    whjson::Value o;
    o.type = whjson::Type::Object;
    o.object["service"] = whjson::Value("dimensionless-1d-water-hammer-cpp");
    o.object["version"] = whjson::Value(wh::versionString());
    o.object["description"] =
        whjson::Value("Linear water-hammer trial calculation with an optional "
                      "valve-end accumulator (method of characteristics, "
                      "frictionless); C++ solver core with checkpointable "
                      "segmented continuation.");
    whjson::Value endpoints;
    endpoints.type = whjson::Type::Array;
    auto addEp = [&](const char* e) { endpoints.array.emplace_back(e); };
    addEp("/health");
    addEp("GET|POST /water-hammer?closure_time=&compliance=");
    addEp("GET|POST /water-hammer/segment");
    o.object["endpoints"] = std::move(endpoints);

    whjson::Value inputs;
    inputs.type = whjson::Type::Object;
    whjson::Value ct; ct.type = whjson::Type::Object;
    ct.object["range"] = [&] { whjson::Value a; a.type = whjson::Type::Array;
        a.array.emplace_back(0.25); a.array.emplace_back(1.0); return a; }();
    ct.object["meaning"] = whjson::Value("closure duration tc (seconds)");
    inputs.object["closure_time"] = std::move(ct);
    whjson::Value cp; cp.type = whjson::Type::Object;
    cp.object["range"] = [&] { whjson::Value a; a.type = whjson::Type::Array;
        a.array.emplace_back(1e-6); a.array.emplace_back(1.0); return a; }();
    cp.object["special"] = whjson::Value("0 means accumulator removed");
    inputs.object["compliance"] = std::move(cp);
    o.object["inputs"] = std::move(inputs);

    whjson::Value seg;
    seg.type = whjson::Type::Object;
    seg.object["duration"] = whjson::Value(
        "positive integer multiple of 1/128 seconds; cumulative <= 16");
    seg.object["first_segment"] = whjson::Value(
        "JSON body must include compliance (original range) and duration");
    seg.object["continuation"] = whjson::Value(
        "pass the opaque 'state' token from the previous segment response");
    seg.object["flow_policy"] = whjson::Value(
        "target_flow (finite non-negative) linearly ramps from the segment-start "
        "flow; hold=true or mode=\"hold\" keeps the start flow");
    seg.object["state_limit_bytes"] =
        whjson::Value::integer((int64_t)wh::STATE_LIMIT_BYTES);
    o.object["segment_api"] = std::move(seg);
    return o.dump();
}

// Returns body and sets status.  Never throws across the thread boundary.
void route(const HttpRequest& req, int& status, std::string& body) {
    status = 200;
    if (req.method == "OPTIONS") {
        status = 204;
        body.clear();
        return;
    }
    if (req.path == "/health") {
        body = "{\"status\":\"ok\",\"service\":\"water-hammer-cpp\"}";
        return;
    }
    if (req.path == "/" || req.path == "/index.html") {
        body = serviceInfoJson();
        return;
    }

    try {
        if (req.path == "/water-hammer") {
            whjson::Value params;
            if (req.method == "GET") {
                params = queryToJson(parseQuery(req.query));
            } else if (req.method == "POST") {
                std::string err;
                params = whjson::Value::parse(req.body.empty() ? "{}" : req.body,
                                              &err);
                if (!err.empty() || !params.isObject())
                    throw wh::WhError("request body must be a JSON object");
            } else {
                status = 405;
                body = "{\"error\":\"method not allowed\"}";
                return;
            }
            body = wh::buildFullResponse(params, status);
            return;
        }

        if (isSegmentPath(req.path)) {
            whjson::Value params;
            if (req.method == "GET") {
                params = queryToJson(parseQuery(req.query));
            } else if (req.method == "POST") {
                std::string err;
                params = whjson::Value::parse(req.body.empty() ? "{}" : req.body,
                                              &err);
                if (!err.empty() || !params.isObject())
                    throw wh::WhError("request body must be a JSON object");
            } else {
                status = 405;
                body = "{\"error\":\"method not allowed\"}";
                return;
            }
            body = wh::buildSegmentResponse(params, status);
            return;
        }

        status = 404;
        whjson::Value e;
        e.type = whjson::Type::Object;
        e.object["error"] = whjson::Value("unknown path " + req.path);
        body = e.dump();
    } catch (const wh::WhError& e) {
        status = e.http_status;
        whjson::Value o;
        o.type = whjson::Type::Object;
        o.object["error"] = whjson::Value(e.message);
        body = o.dump();
    } catch (const std::exception& e) {
        status = 400;
        whjson::Value o;
        o.type = whjson::Type::Object;
        o.object["error"] = whjson::Value(std::string("bad request: ") + e.what());
        body = o.dump();
    }
}

void handleConnection(int fd) {
    struct TimeoutGuard {
        int fd;
        ~TimeoutGuard() { ::close(fd); }
    } guard{fd};
    struct timeval tv;
    tv.tv_sec = 20;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    HttpRequest req;
    if (!readRequest(fd, req)) {
        sendResponse(fd, 400, "{\"error\":\"malformed HTTP request\"}");
        return;
    }
    int status = 500;
    std::string body;
    route(req, status, body);
    if (status == 204) {
        std::string h = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n"
                        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n"
                        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                        "Access-Control-Allow-Headers: Content-Type\r\n\r\n";
        ::send(fd, h.data(), h.size(), MSG_NOSIGNAL);
        return;
    }
    sendResponse(fd, status, body);
}

int runHealthcheck(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, (sockaddr*)&addr, sizeof(addr)) != 0) {
        std::cerr << "healthcheck: connect failed: " << std::strerror(errno) << "\n";
        ::close(fd);
        return 1;
    }
    const char* req = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      "Connection: close\r\n\r\n";
    if (::send(fd, req, std::strlen(req), MSG_NOSIGNAL) <= 0) {
        ::close(fd);
        return 1;
    }
    std::string response;
    char buf[4096];
    while (response.size() < 65536) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) response.append(buf, (size_t)n);
        else break;
    }
    ::close(fd);
    bool ok = response.find("HTTP/1.1 200") != std::string::npos &&
              response.find("\"status\":\"ok\"") != std::string::npos;
    std::cout << (ok ? "healthcheck OK" : "healthcheck FAILED") << "\n";
    return ok ? 0 : 1;
}

int envPort() {
    const char* p = std::getenv("PORT");
    if (p && *p) {
        try { return std::stoi(p); } catch (...) {}
    }
    return 8000;
}

}  // namespace

int main(int argc, char** argv) {
    int port = envPort();
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--healthcheck" || a == "healthcheck") {
            for (int j = i + 1; j < argc; ++j) {
                if (std::string(argv[j]) == "--port" && j + 1 < argc)
                    port = std::stoi(argv[j + 1]);
                else if (std::string(argv[j]).rfind("--port=", 0) == 0)
                    port = std::stoi(std::string(argv[j]).substr(7));
            }
            return runHealthcheck(port);
        }
        if (a == "--port" && i + 1 < argc) port = std::stoi(argv[++i]);
        else if (a.rfind("--port=", 0) == 0) port = std::stoi(a.substr(7));
        else if (a == "--help" || a == "-h") {
            std::cout << "usage: water-hammer-server [--port N] [--healthcheck]\n";
            return 0;
        }
    }

    // Install SIGINT/SIGTERM with sa_flags = 0 (no SA_RESTART) so a blocked
    // accept() returns EINTR and the loop can exit promptly on `docker stop`.
    struct sigaction stopAction{};
    stopAction.sa_handler = onSignal;
    sigemptyset(&stopAction.sa_mask);
    stopAction.sa_flags = 0;
    sigaction(SIGINT, &stopAction, nullptr);
    sigaction(SIGTERM, &stopAction, nullptr);
    // Ignore SIGPIPE: writes to closed sockets report EPIPE instead.
    std::signal(SIGPIPE, SIG_IGN);

    int listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) {
        std::cerr << "socket() failed: " << std::strerror(errno) << "\n";
        return 1;
    }
    int one = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(listenFd, (sockaddr*)&addr, sizeof(addr)) != 0) {
        std::cerr << "bind(0.0.0.0:" << port << ") failed: "
                  << std::strerror(errno) << "\n";
        ::close(listenFd);
        return 1;
    }
    if (::listen(listenFd, 128) != 0) {
        std::cerr << "listen() failed: " << std::strerror(errno) << "\n";
        ::close(listenFd);
        return 1;
    }
    std::cout << "water-hammer C++ API (" << wh::versionString()
              << ") listening on 0.0.0.0:" << port << std::endl;

    while (!g_stop.load()) {
        sockaddr_in client{};
        socklen_t clen = sizeof(client);
        int fd = ::accept(listenFd, (sockaddr*)&client, &clen);
        if (fd < 0) {
            if (errno == EINTR) {
                if (g_stop.load()) break;
                continue;
            }
            if (g_stop.load()) break;
            std::cerr << "accept() failed: " << std::strerror(errno) << "\n";
            continue;
        }
        std::thread([fd]() { handleConnection(fd); }).detach();
    }
    ::close(listenFd);
    std::cout << "server shutting down\n";
    return 0;
}
