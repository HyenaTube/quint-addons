// SPDX-License-Identifier: GPL-3.0-or-later
// GET over plain HTTP, for servers in the home network. No HTTPS yet.
#pragma once
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>

namespace addon {

struct Reply {
    int status = 0;  // 0: no complete answer
    std::string body;
};

inline std::string lower(std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32); return s; }

struct Address { std::string host, port = "80", path = "/"; };
inline bool readUrl(const std::string& url, Address& a) {
    if (lower(url.substr(0, 7)) != "http://") return false;
    const auto end = std::min(url.find_first_of("/?#", 7), url.size());
    a.host = url.substr(7, end - 7);
    if (end < url.size() && url[end] != '#') a.path = (url[end] == '/' ? "" : "/") + url.substr(end, url.find('#', end) - end);
    if (const auto colon = a.host.rfind(':'); colon != std::string::npos) { a.port = a.host.substr(colon + 1); a.host.resize(colon); }
    return !a.host.empty() && a.host.find('@') == std::string::npos && !a.port.empty() && a.port.size() < 6 && a.port.find_first_not_of("0123456789") == std::string::npos;
}

// One request on a new connection. `head` holds extra lines, each ending with \r\n.
inline Reply request(const std::string& method, const std::string& url, const std::string& head, const std::string& data, std::size_t maxBody = 16u << 20) {
    Reply out;
    Address a;
    if (!readUrl(url, a)) return out;
    addrinfo want{}, *found = nullptr;
    want.ai_family = AF_INET;
    want.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(a.host.c_str(), a.port.c_str(), &want, &found) || !found) return out;
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    const timeval limit{8, 0};
    if (s >= 0) { setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit); }
    bool good = s >= 0 && connect(s, found->ai_addr, found->ai_addrlen) == 0;
    freeaddrinfo(found);
    const std::string text = method + " " + a.path + " HTTP/1.1\r\nHost: " + a.host + (a.port == "80" ? "" : ":" + a.port) + "\r\nConnection: close\r\n" + head +
        (data.empty() ? "" : "Content-Length: " + std::to_string(data.size()) + "\r\n") + "\r\n" + data;
    for (std::size_t at = 0; good && at < text.size();) {
        const auto n = send(s, text.data() + at, text.size() - at, 0);
        if (n <= 0) good = false; else at += std::size_t(n);
    }
    std::string in;
    char part[16384];
    for (std::size_t end = std::string::npos; good;) {
        // Some servers keep the line open although asked not to.
        if (end == std::string::npos && (end = in.find("\r\n\r\n")) != std::string::npos) {
            const auto l = lower(in.substr(0, end)).find("\r\ncontent-length:");
            if (l != std::string::npos) maxBody = std::min<std::size_t>(maxBody, std::strtoul(in.c_str() + l + 17, nullptr, 10));
        }
        if (end != std::string::npos && in.size() - end - 4 >= maxBody) break;
        const auto n = recv(s, part, sizeof part, 0);
        if (n < 0) good = false;
        if (n <= 0) break;
        in.append(part, std::size_t(n));
    }
    if (s >= 0) close(s);
    const auto end = in.find("\r\n\r\n");
    if (!good || end == std::string::npos || in.compare(0, 7, "HTTP/1.") != 0) return out;
    if (lower(in.substr(0, end)).find("\r\ntransfer-encoding: chunked") == std::string::npos) out.body = in.substr(end + 4);
    else for (std::size_t at = end + 4;;) {
        const auto line = in.find("\r\n", at);
        if (line == std::string::npos) return out;
        const auto n = std::strtoul(in.c_str() + at, nullptr, 16);
        if (!n) break;
        if (n > in.size() || line + 2 + n > in.size()) return out;
        out.body.append(in, line + 2, n);
        at = line + 2 + n + 2;
    }
    out.status = std::atoi(in.c_str() + 9);
    return out;
}
inline Reply get(const std::string& url) { return request("GET", url, "", ""); }

}  // namespace addon
