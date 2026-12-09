#include "upload.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <render/codecs/codecs.h>
#include <render/core/image_orientation.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>
using namespace blast;
namespace {
struct Temp {
    std::string path;
    explicit Temp(std::string_view data = {}) {
        char name[] = "/tmp/blast-upload-XXXXXX";
        int fd = mkstemp(name);
        assert(fd >= 0);
        path = name;
        assert(::write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size()));
        close(fd);
    }
    ~Temp() { unlink(path.c_str()); }
};
struct Certificate {
    EVP_PKEY *key = nullptr;
    X509 *cert = nullptr;
    Temp ca;
    Certificate() {
        auto *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
        assert(ctx);
        assert(EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) == 1);
        assert(EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        cert = X509_new();
        assert(cert);
        X509_set_version(cert, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
        X509_gmtime_adj(X509_get_notBefore(cert), -60);
        X509_gmtime_adj(X509_get_notAfter(cert), 3600);
        X509_set_pubkey(cert, key);
        auto *name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0);
        X509_set_issuer_name(cert, name);
        auto extension = [&](int nid, const char *text) {
            auto *e = X509V3_EXT_conf_nid(nullptr, nullptr, nid, const_cast<char *>(text));
            assert(e);
            assert(X509_add_ext(cert, e, -1));
            X509_EXTENSION_free(e);
        };
        extension(NID_basic_constraints, "critical,CA:TRUE");
        extension(NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
        assert(X509_sign(cert, key, EVP_sha256()));
        FILE *out = fopen(ca.path.c_str(), "w");
        assert(out);
        assert(PEM_write_X509(out, cert));
        fclose(out);
    }
    ~Certificate() {
        X509_free(cert);
        EVP_PKEY_free(key);
    }
};
struct Server {
    enum class Reply { AfterBody, AfterHeaders, Stall };
    SSL_CTX *context;
    int listener;
    std::thread thread;
    std::string endpoint, wire;
    std::atomic<bool> gotBody{false};
    std::size_t earlyBodyBytes = 0;
    Server(Certificate &cert, std::string response, Reply reply = Reply::AfterBody,
           std::function<void()> onBody = {}) {
        context = SSL_CTX_new(TLS_server_method());
        assert(context);
        assert(SSL_CTX_use_certificate(context, cert.cert) == 1 &&
               SSL_CTX_use_PrivateKey(context, cert.key) == 1);
        listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(listener >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(bind(listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
               listen(listener, 2) == 0);
        socklen_t length = sizeof(addr);
        assert(getsockname(listener, reinterpret_cast<sockaddr *>(&addr), &length) == 0);
        endpoint = "https://localhost:" + std::to_string(ntohs(addr.sin_port)) + "/api";
        thread = std::thread([this, response = std::move(response), reply, onBody] {
            int client = accept(listener, nullptr, nullptr);
            if (client < 0)
                return;
            timeval timeout{5, 0};
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            SSL *ssl = SSL_new(context);
            SSL_set_fd(ssl, client);
            if (SSL_accept(ssl) == 1) {
                std::size_t wanted = 0, headerEnd = std::string::npos;
                char buffer[8192];
                while (true) {
                    int n = SSL_read(ssl, buffer, sizeof(buffer));
                    if (n <= 0)
                        break;
                    wire.append(buffer, n);
                    if (headerEnd == std::string::npos) {
                        headerEnd = wire.find("\r\n\r\n");
                        if (headerEnd != std::string::npos) {
                            auto p = wire.find("Content-Length:");
                            assert(p != std::string::npos);
                            wanted = std::stoull(wire.substr(p + 15));
                            headerEnd += 4;
                        }
                    }
                    if (headerEnd != std::string::npos &&
                        (reply == Reply::AfterHeaders || wire.size() >= headerEnd + wanted)) {
                        gotBody = wire.size() >= headerEnd + wanted;
                        if (gotBody && onBody)
                            onBody();
                        if (reply == Reply::Stall) {
                            // Keep the response outstanding until the client cancels/closes.
                            SSL_read(ssl, buffer, sizeof(buffer));
                        } else {
                            std::size_t offset = 0;
                            while (offset < response.size()) {
                                int count = SSL_write(ssl, response.data() + offset,
                                                      response.size() - offset);
                                if (count <= 0)
                                    break;
                                offset += count;
                            }
                            // Drain the partial request after the early reply.
                            if (reply == Reply::AfterHeaders) {
                                earlyBodyBytes = wire.size() - headerEnd;
                                while ((n = SSL_read(ssl, buffer, sizeof(buffer))) > 0)
                                    earlyBodyBytes += n;
                            }
                        }
                        break;
                    }
                }
            }
            SSL_free(ssl);
            close(client);
        });
    }
    ~Server() {
        shutdown(listener, SHUT_RDWR);
        close(listener);
        if (thread.joinable())
            thread.join();
        SSL_CTX_free(context);
    }
    void join() {
        if (thread.joinable())
            thread.join();
    }
};
std::string response(std::string body, std::string headers = {}, int status = 200) {
    return "HTTP/1.1 " + std::to_string(status) +
           " Result\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) +
           "\r\n" + headers + "\r\n" + body;
}
UploadResult finish(Uploader &uploader) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto result = uploader.takeResult())
            return *result;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "upload failed to settle");
    return {};
}
UploadRequest request(Temp &file, Certificate &cert, Server &server, UploadProvider provider) {
    UploadRequest r;
    r.path = file.path;
    r.mime = "text/plain";
    r.tlsCaFile = cert.ca.path;
    r.endpoint = server.endpoint;
    r.config.provider = provider;
    r.reviewedFile = inspectUploadFile(r.path);
    if (provider == UploadProvider::Custom)
        r.config.customEndpoint = server.endpoint;
    if (tokenUploadProvider(provider)) {
        r.config.customEndpoint = uploadAuthority(server.endpoint);
        r.config.password = "scoped-api-token";
        r.endpoint.clear();
    }
    if (provider == UploadProvider::Soju) {
        r.credentialHost = "localhost";
        r.config.username = "account";
        r.config.password = "private-password";
    }
    return r;
}
void contains(const std::string &text, std::string_view value) {
    assert(text.find(value) != std::string::npos);
}
void absent(const std::string &text, std::string_view value) {
    assert(text.find(value) == std::string::npos);
}
StagedUpload prepare(Uploader &uploader, UploadPreparation request) {
    assert(uploader.prepare(std::move(request)));
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto result = uploader.takePreparation())
            return std::move(*result);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "image preparation failed to settle");
    return {};
}
std::string read(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
std::string big(std::uint32_t n) {
    return {char(n >> 24), char(n >> 16), char(n >> 8), char(n)};
}
std::string chunk(std::string type, const std::string &data) {
    type += data;
    return big(data.size()) + type + big(crc32(0, reinterpret_cast<const Bytef *>(type.data()), type.size()));
}
std::string pngWithGps() {
    constexpr int width = 1620, height = 4;
    std::string exif("MM\0*\0\0\0\x08\0\x02\x01\x12\0\x03\0\0\0\x01\0\x06\0\0"
                     "\x88\x25\0\x04\0\0\0\x01\0\0\0\x26\0\0\0\0"
                     "\0\x01\0\x01\0\x02\0\0\0\x02N\0\0\0\0\0\0\0",
                     56);
    std::string raw((width * 3 + 1) * height, '\0');
    std::vector<Bytef> compressed(compressBound(raw.size()));
    uLong size = compressed.size();
    assert(compress2(compressed.data(), &size, reinterpret_cast<const Bytef *>(raw.data()), raw.size(), 0) == Z_OK);
    return "\x89PNG\r\n\x1a\n" +
           chunk("IHDR", big(width) + big(height) + std::string("\x08\x02\0\0\0", 5)) +
           chunk("eXIf", exif) + chunk("tEXt", std::string("Author\0private-name", 19)) +
           chunk("IDAT", {reinterpret_cast<const char *>(compressed.data()), size}) + chunk("IEND", {});
}
void checkPrivateImages(Uploader &uploader, Certificate &cert, const std::string &link) {
    const auto original = pngWithGps();
    Temp file(original);
    auto reviewed = prepare(uploader, {.path = file.path, .mime = "application/octet-stream",
                                       .filename = "camera-owner.png", .identity = inspectUploadFile(file.path)});
    assert(reviewed.temporary && reviewed.canReduce && reviewed.path != file.path);
    assert(reviewed.filename == "image.png");
    struct stat access{};
    assert(stat(reviewed.path.c_str(), &access) == 0 && (access.st_mode & 0777) == 0600);
    auto clean = read(reviewed.path);
    absent(clean, "private-name");
    absent(clean, std::string_view("\x88\x25", 2)); // GPS IFD pointer
    assert(exifOrientation(reinterpret_cast<const std::uint8_t *>(clean.data()), clean.size()) ==
           ImageOrientation::Rotate90);
    assert(read(file.path) == original);
    auto resized = prepare(uploader, {.path = reviewed.path, .mime = reviewed.mime,
                                      .identity = reviewed.identity, .reduce = true});
    assert(resized.temporary && resized.identity && resized.identity->size < clean.size());
    const auto reduced = read(resized.path);
    auto decoded = codecs::decodeRasterImage(reinterpret_cast<const std::uint8_t *>(reduced.data()), reduced.size());
    assert(decoded && decoded->height == 1600 && decoded->width < decoded->height);
    assert(read(reviewed.path) == clean);
    Server server(cert, response(link));
    auto outgoing = request(file, cert, server, UploadProvider::CrafterBin);
    outgoing.path = resized.path;
    outgoing.reviewedFile = resized.identity;
    outgoing.filename = resized.filename;
    outgoing.mime = resized.mime;
    assert(uploader.start(outgoing) && finish(uploader));
    server.join();
    contains(server.wire, "\r\n\r\n" + reduced + "\r\n--");
    contains(server.wire, "filename=\"image.webp\"");
    absent(server.wire, "camera-owner");

    const std::string prefix("GIF89a\x01\0\x01\0\x80\0\0\0\0\0\xff\xff\xff", 19);
    const std::string frame("\x21\xf9\x04\0\x0a\0\0\0,\0\0\0\0\x01\0\x01\0\0\x02\x02\x44\x01\0", 23);
    const std::string gif = prefix + std::string("\x21\xfe\x07private\0", 11) + frame + frame + ";";
    auto animation = prepare(uploader, {.mime = "image/gif", .bytes = gif});
    assert(animation.temporary && !animation.canReduce && read(animation.path) == prefix + frame + frame + ";");
    auto apng = original;
    const auto idat = apng.find("IDAT") - 4;
    const auto iend = apng.find("IEND") - 4;
    const auto frameControl = big(1620) + big(4) + big(0) + big(0) +
                              std::string("\0\x01\0\x0a\0\0", 6);
    auto animationStart = chunk("acTL", big(2) + big(0)) + chunk("fcTL", big(0) + frameControl);
    auto secondFrame = chunk("fcTL", big(1) + frameControl) +
                       chunk("fdAT", big(2) + apng.substr(idat + 8, iend - idat - 12));
    apng.insert(iend, secondFrame);
    apng.insert(idat, animationStart);
    auto pngAnimation = prepare(uploader, {.mime = "image/png", .bytes = std::move(apng)});
    assert(pngAnimation.temporary && !pngAnimation.canReduce);
    const auto stagedApng = read(pngAnimation.path);
    contains(stagedApng, animationStart);
    contains(stagedApng, secondFrame);
    absent(stagedApng, "private-name");
    auto unchanged = prepare(uploader, {.mime = "image/svg+xml", .bytes = "<svg>metadata</svg>"});
    assert(unchanged.temporary && unchanged.requiresOriginalConsent &&
           read(unchanged.path) == "<svg>metadata</svg>");
    contains(unchanged.notice, "Metadata was not removed");
    auto malformed = prepare(uploader, {.mime = "application/octet-stream", .bytes = "\x89PNG\r\n\x1a\n"});
    assert(!malformed.identity && malformed.path.empty());
    contains(malformed.error, "Could not remove metadata");
    Temp mislabelled("not a WebP image");
    auto invalidWebp = prepare(uploader, {.path = mislabelled.path, .mime = "image/webp",
                                         .identity = inspectUploadFile(mislabelled.path)});
    assert(!invalidWebp.identity && invalidWebp.path.empty());
    contains(invalidWebp.error, "Could not remove metadata");
    constexpr std::string_view reviewedBytes = "reviewed document contents";
    Temp document(reviewedBytes);
    const auto selected = inspectUploadFile(document.path);
    auto staged = prepare(uploader, {.path = document.path, .mime = "application/octet-stream",
                                     .filename = "document.bin",
                                     .identity = selected});
    assert(staged.temporary && staged.identity && !staged.requiresOriginalConsent &&
           staged.path != document.path);
    std::ofstream(document.path, std::ios::binary | std::ios::trunc) << "unreviewed contents";
    auto changed = prepare(uploader, {.path = document.path, .mime = "application/octet-stream",
                                       .identity = selected});
    assert(!changed.identity && changed.path.empty());
    contains(changed.error, "changed before review");
    Server documentServer(cert, response(link));
    auto sendDocument = request(document, cert, documentServer, UploadProvider::CrafterBin);
    sendDocument.path = staged.path;
    sendDocument.reviewedFile = staged.identity;
    sendDocument.filename = staged.filename;
    assert(uploader.start(sendDocument) && finish(uploader));
    documentServer.join();
    contains(documentServer.wire, "\r\n\r\n" + std::string(reviewedBytes) + "\r\n--");
    absent(documentServer.wire, "unreviewed contents");
}
} // namespace
int main() {
    signal(SIGPIPE, SIG_IGN);
    assert(uploadEndpoint(UploadConfig{}) == "https://crafterbin.glennstack.dev");
    assert(UploadConfig{}.litterboxExpiry == "24h");
    {
        UploadConfig c;
        c.provider = UploadProvider::Custom;
        c.customEndpoint = "https://example.org/#upload";
        assert(!validateUploadConfig(c).empty());
    }
    for (int i = 0; i <= static_cast<int>(UploadProvider::Chibisafe); ++i)
        assert(parseUploadProvider(uploadProviderToken(static_cast<UploadProvider>(i))) ==
               static_cast<UploadProvider>(i));
    assert(!safeUploadUrl("https://user:secret@example.org/a"));
    assert(!safeUploadUrl("https://example.org/a\r\nPRIVMSG"));
    assert(!safeUploadUrl("https://example.org/%0a"));
    assert(!safeUploadUrl("http://example.org/a"));
    assert(safeUploadUrl("http://example.org/a", false));
    assert(uploadAuthority("https:///example.org:8443/path?token=hidden") ==
           "https://example.org:8443");
    assert(uploadAuthority("https://[::1]:443/path") == "https://[::1]");
    assert(!safeUploadUrl("https://[fe80::1%25eth0]/path"));
    assert(uploadAuthority("https://[fe80::1%25eth0]/path").empty());
    assert(uploadAuthority("https://user:secret@example.org/a").empty());
    assert(trustedSojuUploadEndpoint("https://files.example.org/x", "example.org"));
    assert(!trustedSojuUploadEndpoint("https://notexample.org/x", "example.org"));
    assert(!trustedSojuUploadEndpoint("https://example.org.evil/x", "example.org"));
    assert(trustedSojuUploadEndpoint("https://private.test/x", "example.org", "private.test"));
    assert(!trustedSojuUploadEndpoint("https://evil.127.0.0.1/x", "127.0.0.1"));
    assert(trustedSojuUploadEndpoint("https://[::1]/x", "0:0:0:0:0:0:0:1"));
    assert(!trustedSojuUploadEndpoint("https://[::2]/x", "::1"));
    assert(!trustedSojuUploadEndpoint("https://files.example.org/x#section", "example.org"));
    assert(!sameUploadAuthority("https://example.org", "https://example.org:444"));
    Certificate cert;
    {
        Uploader uploader;
        checkPrivateImages(uploader, cert, "https://files.example.org/private");
    }
    Temp file("streamed-file-data\n");
    const std::string link = "https://files.example.org/result";
    // Every provider gets a real TLS exchange; inspect protocol fields and actual streamed bytes.
    for (int i = 0; i != 8; ++i) {
        auto p = static_cast<UploadProvider>(i);
        auto body = p == UploadProvider::Uguu ? "{\"files\":[{\"url\":\"" + link + "\"}]}"
                    : p == UploadProvider::CNet
                        ? "{\"url\":\"" + link + "\",\"delete_key\":\"not-retained\"}"
                        : link + "\n";
        Server server(cert,
                      response(body, p == UploadProvider::Soju ? "Location: " + link + "\r\n" : "",
                               p == UploadProvider::Soju ? 201 : 200));
        auto r = request(file, cert, server, p);
        if (p == UploadProvider::Custom) {
            r.config.username = "account";
            r.config.password = "private-password";
        }
        Uploader uploader;
        assert(uploader.start(r));
        assert(!uploader.start(r));
        auto result = finish(uploader);
        assert(result && result.url == link);
        server.join();
        auto progress = uploader.takeProgress();
        assert(progress && progress->sent == 19 && progress->total == 19 && progress->complete);
        assert(!uploader.takeProgress());
        contains(server.wire, "streamed-file-data\n");
        absent(result.message, "private-password");
        if (p == UploadProvider::CNet || p == UploadProvider::Soju) {
            assert(server.wire.starts_with(p == UploadProvider::CNet ? "PUT " : "POST "));
            contains(server.wire, "Content-Type: text/plain");
            if (p == UploadProvider::CNet) {
                contains(server.wire, "X-FileName:");
                contains(server.wire, "X-UUID:");
                contains(server.wire, "Accept: application/json");
            } else {
                contains(server.wire, "Content-Disposition: attachment; filename=\"");
                contains(server.wire, "Authorization: Basic ");
            }
        } else {
            contains(server.wire, "multipart/form-data");
            contains(server.wire, p == UploadProvider::Uguu ? "name=\"files[]\""
                                  : (p == UploadProvider::Litterbox || p == UploadProvider::Catbox)
                                      ? "name=\"fileToUpload\""
                                      : "name=\"file\"");
            if (p == UploadProvider::CrafterBin || p == UploadProvider::Custom) {
                contains(server.wire, "name=\"secret\"");
                contains(server.wire, "name=\"expires\"\r\n\r\n168");
            } else {
                absent(server.wire, "name=\"secret\"");
                absent(server.wire, "name=\"expires\"");
            }
            if (p == UploadProvider::Litterbox || p == UploadProvider::Catbox)
                contains(server.wire, "name=\"reqtype\"\r\n\r\nfileupload");
            if (p == UploadProvider::Litterbox)
                contains(server.wire, "name=\"time\"\r\n\r\n24h");
            if (p == UploadProvider::Custom) {
                contains(server.wire, "name=\"expiration\"\r\n\r\nnever");
                contains(server.wire, "name=\"burn_after\"\r\n\r\n0");
                contains(server.wire, "name=\"privacy\"\r\n\r\nunlisted");
                contains(server.wire, "name=\"syntax_highlight\"\r\n\r\nnone");
                contains(server.wire, "name=\"uploader_password\"\r\n\r\nprivate-password");
                contains(server.wire, "Authorization: Basic ");
            } else
                absent(server.wire, "Authorization:");
        }
    }
    {
        Server server(cert, response(link));
        Uploader uploader;
        auto r = request(file, cert, server, UploadProvider::Custom);
        r.config.secret = false;
        r.config.expiryHours.clear();
        r.config.password = "password-only";
        assert(uploader.start(r));
        assert(finish(uploader));
        server.join();
        absent(server.wire, "name=\"secret\"");
        absent(server.wire, "name=\"expires\"");
        absent(server.wire, "Authorization:");
        contains(server.wire, "name=\"uploader_password\"\r\n\r\npassword-only");
    }
    auto exchange = [&](UploadProvider p, std::string body, std::string headers, int status,
                        std::function<void(UploadRequest &)> adjust = {},
                        std::function<void()> onBody = {}) {
        Server server(cert, response(std::move(body), std::move(headers), status),
                      Server::Reply::AfterBody, onBody);
        auto r = request(file, cert, server, p);
        if (adjust)
            adjust(r);
        Uploader uploader;
        assert(uploader.start(r));
        return finish(uploader);
    };
    for (auto provider : {UploadProvider::Zipline, UploadProvider::Chibisafe}) {
        const auto body = provider == UploadProvider::Zipline ? "{\"files\":[{\"url\":\"" + link + "\"}]}"
                                                              : "{\"filename\":\"fixture.png\"}";
        Server server(cert, response(body));
        Uploader uploader;
        auto r = request(file, cert, server, provider);
        assert(uploader.start(r));
        auto uploaded = finish(uploader);
        server.join();
        assert(uploaded && uploaded.url == (provider == UploadProvider::Zipline
                                                ? link : uploadAuthority(server.endpoint) + "/fixture.png"));
        contains(server.wire, provider == UploadProvider::Zipline ? "POST /api/upload "
                                                                    : "POST /api/v1/upload ");
        contains(server.wire, "name=\"file\"");
        contains(server.wire, provider == UploadProvider::Zipline ? "Authorization: scoped-api-token\r\n"
                                                                    : "X-API-Key: scoped-api-token\r\n");
        absent(server.wire, "name=\"uploader_password\"");
        r.endpoint = "https://localhost:1/api/upload";
        assert(uploader.start(r));
        assert(finish(uploader).error == UploadError::InvalidRequest);
    }
    {
        Server server(cert, response("{\"url\":\"" + link + "\"}"));
        Uploader uploader;
        auto r = request(file, cert, server, UploadProvider::Chibisafe);
        r.config.customEndpoint += "/api/upload";
        assert(uploader.start(r) && finish(uploader).url == link);
        server.join();
        contains(server.wire, "POST /api/upload ");
        contains(server.wire, "name=\"file[]\"");
    }
    assert(exchange(UploadProvider::Zipline, "{\"files\":[\"" + link + "\"]}", "", 200).url == link);
    assert(exchange(UploadProvider::Zipline, "{\"files\":[{\"url\":\"http://example.org/a\"}]}",
                    "", 200).error == UploadError::Response);
    assert(exchange(UploadProvider::Chibisafe, "{\"filename\":\"../../other\"}", "", 200).error ==
           UploadError::Response);
    assert(exchange(UploadProvider::Zipline, "", "Location: https://unrelated.invalid/\r\n", 307).error ==
           UploadError::Http);
    auto result = exchange(UploadProvider::Custom, "", "Location: /upload/slug\r\n", 303);
    assert(result && result.url.ends_with("/file/slug"));
    result = exchange(UploadProvider::Custom, "", "Location: /upload/slug\r\n", 302);
    assert(result && result.url.ends_with("/file/slug"));
    result =
        exchange(UploadProvider::Custom, "", "Location: https://evil.invalid/upload/slug\r\n", 302);
    assert(result.error == UploadError::Response);
    absent(result.message, "evil.invalid");
    result = exchange(UploadProvider::Custom, "", "Location: /incorrect\r\n", 302);
    assert(result.error == UploadError::Http);
    for (int status : {301, 304, 307, 308}) {
        result = exchange(UploadProvider::Custom, "", "Location: /upload/slug\r\n", status);
        assert(result.error == UploadError::Http);
    }
    result = exchange(UploadProvider::Soju, "", "Location: /relative\r\n", 201);
    assert(result && result.url.ends_with("/relative"));
    result = exchange(UploadProvider::Soju, "", "Location: /relative\r\n", 200);
    assert(result.error == UploadError::Http);
    result = exchange(UploadProvider::Soju, "", "", 201);
    assert(result.error == UploadError::Response);
    result = exchange(UploadProvider::Soju, "", "Location: http://example.org/file\r\n", 201);
    assert(result.error == UploadError::Response);
    result = exchange(UploadProvider::Soju, "", "Location: /one\r\nLocation: /two\r\n", 201);
    assert(result.error == UploadError::Response);
    result = exchange(UploadProvider::CrafterBin, link, "Location: /retry\r\n", 302);
    assert(result.error == UploadError::Http);
    result = exchange(UploadProvider::CrafterBin, "secret-body-token", "", 500);
    assert(result.error == UploadError::Http);
    absent(result.message, "secret-body-token");
    {
        constexpr std::size_t size = 16 * 1024 * 1024;
        Temp largeFile;
        assert(truncate(largeFile.path.c_str(), size) == 0);
        Server server(cert, response("", "", 413), Server::Reply::AfterHeaders);
        Uploader uploader;
        assert(uploader.start(request(largeFile, cert, server, UploadProvider::CNet)));
        result = finish(uploader);
        server.join();
        // Leave a larger gap than curl could have read ahead without sending.
        assert(server.earlyBodyBytes < size / 2);
        assert(result.error == UploadError::Http);
        contains(result.message, "HTTP 413");
    }
    for (auto body : {"not-json", "{\"files\":null}", "{\"files\":[7]}",
                      "{\"files\":[{\"url\":\"https://example.org/x\\nPRIVMSG\"}]}"}) {
        result = exchange(UploadProvider::Uguu, body, "", 200);
        assert(result.error == UploadError::Response);
    }
    result = exchange(UploadProvider::CNet, "{\"url\":42}", "", 200);
    assert(result.error == UploadError::Response);
    result =
        exchange(UploadProvider::Uguu, std::string(32, '[') + "0" + std::string(32, ']'), "", 200);
    assert(result.error == UploadError::Response);
    result = exchange(UploadProvider::CrafterBin, std::string(65536, 'x'), "", 200);
    assert(result.error == UploadError::Response);
    result = exchange(UploadProvider::CrafterBin, link,
                      "X-Large: " + std::string(65536, 'x') + "\r\n", 200);
    assert(result.error == UploadError::Response);
    Certificate unrelated;
    result = exchange(UploadProvider::CrafterBin, link, "", 200,
                      [&](auto &r) { r.tlsCaFile = unrelated.ca.path; });
    assert(result.error == UploadError::Tls);
    // Initial size/regular-file/credential authority failures happen without connecting.
    for (int mode = 0; mode != 4; ++mode) {
        UploadRequest r;
        r.path = file.path;
        r.endpoint = "https://localhost:1/api";
        r.reviewedFile = inspectUploadFile(r.path);
        if (mode == 0)
            r.config.maxBytes = 1;
        if (mode == 1)
            r.path = "/dev/null";
        if (mode == 2)
            r.path = file.path + "/missing";
        if (mode == 3) {
            r.config.provider = UploadProvider::Soju;
            r.config.username = "private-user";
            r.config.password = "private-pass";
            r.credentialHost = "unrelated.invalid";
        }
        Uploader uploader;
        assert(uploader.start(r));
        result = finish(uploader);
        assert(result.error == (mode == 0   ? UploadError::Size
                                : mode == 3 ? UploadError::InvalidRequest
                                            : UploadError::File));
        absent(result.message, "private-user");
        absent(result.message, "private-pass");
    }
    // A replaced path cannot silently upload a different file than the reviewed one.
    {
        UploadRequest r;
        r.path = file.path;
        r.endpoint = "https://localhost:1/api";
        r.reviewedFile = inspectUploadFile(r.path);
        Temp replacement("different-file");
        assert(rename(replacement.path.c_str(), file.path.c_str()) == 0);
        Uploader uploader;
        assert(uploader.start(r));
        result = finish(uploader);
        assert(result.error == UploadError::File);
    }
    // Change after the final streamed byte is still detected before accepting the URL.
    result = exchange(UploadProvider::CrafterBin, link, "", 200, {}, [&] {
        std::ofstream out(file.path, std::ios::app);
        out << "changed";
    });
    assert(result.error == UploadError::File);
    result = exchange(UploadProvider::CrafterBin, link, "", 200, {},
                      [&] { assert(truncate(file.path.c_str(), 0) == 0); });
    assert(result.error == UploadError::File);
    for (const auto provider : {UploadProvider::CrafterBin, UploadProvider::Zipline, UploadProvider::Chibisafe}) {
        Server server(cert, "", Server::Reply::Stall);
        Uploader uploader;
        auto r = request(file, cert, server, provider);
        assert(uploader.start(r));
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!server.gotBody && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(server.gotBody);
        uploader.cancel();
        result = finish(uploader);
        assert(result.error == UploadError::Cancelled);
        server.join();
    }
    {
        // A late Cancel between validated completion and result consumption cannot erase
        // the remotely created resource. Completion is semantic, not a sleep-based race.
        Server server(cert, response(link));
        Uploader uploader;
        auto r = request(file, cert, server, UploadProvider::CrafterBin);
        assert(uploader.start(r));
        bool completed = false;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!completed && std::chrono::steady_clock::now() < deadline) {
            if (auto progress = uploader.takeProgress())
                completed = progress->complete;
            if (!completed)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(completed);
        uploader.cancel();
        result = finish(uploader);
        assert(result && result.url == link);
        server.join();
    }
    std::cout << "upload-check: local TLS protocols and boundaries passed\n";
}
