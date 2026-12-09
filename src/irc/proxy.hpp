#pragma once
#include <algorithm>
#include <arpa/inet.h>
#include <string>
#include <string_view>

namespace blast::irc {
enum class ProxyType { HttpConnect, Socks5 };
struct ProxyConfig {
    ProxyType type = ProxyType::HttpConnect;
    std::string host;
    int port = 0;
    std::string username, password;
    bool operator==(const ProxyConfig &) const = default;
};

inline bool proxyHostValid(const std::string &host) {
    if (host.empty() || host.size() > 253)
        return false;
    if (host.find(':') != std::string::npos) {
        in6_addr ip{};
        return host.find('\0') == std::string::npos && inet_pton(AF_INET6, host.c_str(), &ip) == 1;
    }
    return host.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") ==
           std::string::npos;
}

inline std::string_view proxyConfigError(const ProxyConfig &proxy) {
    if (proxy.type != ProxyType::HttpConnect && proxy.type != ProxyType::Socks5)
        return "Choose HTTP CONNECT or SOCKS5 for the proxy type.";
    if (!proxyHostValid(proxy.host) || proxy.port < 1 || proxy.port > 65535)
        return "Enter a proxy hostname or IP address (without brackets) and a port from 1 to 65535.";
    if (proxy.username.empty() != proxy.password.empty())
        return "Enter both proxy username and password, or leave both empty.";
    const auto hasControl = [](const std::string &value) {
        return std::ranges::any_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; });
    };
    if (proxy.username.size() > 255 || proxy.password.size() > 255 || hasControl(proxy.username) ||
        hasControl(proxy.password) ||
        (proxy.type == ProxyType::HttpConnect && proxy.username.find(':') != std::string::npos))
        return "Proxy credentials cannot contain controls or exceed 255 bytes; "
               "HTTP usernames cannot contain colons.";
    return {};
}
} // namespace blast::irc
