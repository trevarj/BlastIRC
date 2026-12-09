#include "upload.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <render/codecs/codecs.h>
#include <render/core/image_orientation.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <webp/decode.h>
#include <webp/encode.h>
#include <zlib.h>

namespace blast {
StagedUpload::~StagedUpload() {
    if (temporary)
        unlink(path.c_str());
}
StagedUpload::StagedUpload(StagedUpload &&other) noexcept { *this = std::move(other); }
StagedUpload &StagedUpload::operator=(StagedUpload &&other) noexcept {
    using std::swap;
    swap(path, other.path);
    swap(mime, other.mime);
    swap(filename, other.filename);
    swap(notice, other.notice);
    swap(error, other.error);
    swap(identity, other.identity);
    swap(temporary, other.temporary);
    swap(canReduce, other.canReduce);
    swap(requiresOriginalConsent, other.requiresOriginalConsent);
    return *this;
}
namespace {
struct Fd {
    int value;
    ~Fd() {
        if (value >= 0)
            close(value);
    }
};
constexpr std::size_t maxImageBytes = 128ULL * 1024 * 1024;
constexpr int reducedEdge = 1600;
constexpr std::string_view pngMagic = "\x89PNG\r\n\x1a\n";
enum class Format { Other, Png, Jpeg, Gif, Webp };
Format format(std::string_view bytes) {
    if (bytes.starts_with(pngMagic))
        return Format::Png;
    if (bytes.starts_with("\xff\xd8"))
        return Format::Jpeg;
    if (bytes.starts_with("GIF87a") || bytes.starts_with("GIF89a"))
        return Format::Gif;
    if (bytes.size() >= 12 && bytes.starts_with("RIFF") && bytes.substr(8, 4) == "WEBP")
        return Format::Webp;
    return Format::Other;
}
std::uint32_t big(std::string_view s) {
    std::uint32_t value = 0;
    for (unsigned char c : s)
        value = (value << 8) | c;
    return value;
}
void appendBig(std::string &out, std::uint32_t n) {
    for (int shift : {24, 16, 8, 0})
        out.push_back(static_cast<char>(n >> shift));
}
const auto *u8(std::string_view s) { return reinterpret_cast<const std::uint8_t *>(s.data()); }
std::string orientationTiff(std::string_view original) {
    const auto orientation = exifOrientation(u8(original), original.size());
    if (orientation == ImageOrientation::Normal)
        return {};
    std::string tiff("MM\0*\0\0\0\x08\0\x01\x01\x12\0\x03\0\0\0\x01\0\x01\0\0\0\0\0\0", 26);
    tiff[19] = static_cast<char>(orientation);
    return tiff;
}
struct Image {
    std::string bytes;
    unsigned width = 0, height = 0;
    bool animated = false;
};
bool cleanPng(std::string_view bytes, Image &image, const std::atomic<bool> &cancelled) {
    image.bytes.assign(pngMagic);
    const auto orientation = orientationTiff(bytes);
    bytes.remove_prefix(pngMagic.size());
    bool data = false;
    while (bytes.size() >= 12 && !cancelled) {
        const auto size = big(bytes.substr(0, 4));
        if (size > bytes.size() - 12)
            return false;
        const auto type = bytes.substr(4, 4);
        if (!image.width && type != "IHDR")
            return false;
        if (type == "IHDR") {
            if (size != 13 || image.width)
                return false;
            image.width = big(bytes.substr(8, 4));
            image.height = big(bytes.substr(12, 4));
            if (!image.width || !image.height)
                return false;
        } else if (type == "IEND") {
            if (!data || size != 0)
                return false;
            image.bytes.append(bytes.substr(0, 12));
            return true;
        } else if (type == "IDAT") {
            data = true;
        } else if (type == "acTL") {
            if (size != 8)
                return false;
            image.animated = true;
        }
        if ((type == "PLTE" && (!size || size > 768 || size % 3)) ||
            (type == "tRNS" && size > 256) || (type == "fcTL" && (size != 26 || !image.animated)) ||
            (type == "fdAT" && (size < 4 || !image.animated)) ||
            (type == "cHRM" && size != 32) || (type == "gAMA" && size != 4) ||
            (type == "sRGB" && size != 1) || (type == "cICP" && size != 4) ||
            (type == "sBIT" && (!size || size > 4)))
            return false;
        if (type == "IHDR" || type == "PLTE" || type == "IDAT" || type == "tRNS" ||
            type == "acTL" || type == "fcTL" || type == "fdAT" || type == "cHRM" ||
            type == "gAMA" || type == "sRGB" || type == "cICP" || type == "sBIT") {
            image.bytes.append(bytes.substr(0, 12 + size));
        } else if ((bytes[4] & 0x20) == 0) {
            return false;
        }
        if (type == "IHDR" && !orientation.empty()) {
            appendBig(image.bytes, orientation.size());
            const auto begin = image.bytes.size();
            image.bytes += "eXIf";
            image.bytes += orientation;
            appendBig(image.bytes, crc32(0, u8(image.bytes) + begin, 4 + orientation.size()));
        }
        bytes.remove_prefix(12 + size);
    }
    return false;
}
bool cleanJpeg(std::string_view bytes, Image &image, const std::atomic<bool> &cancelled) {
    image.bytes = "\xff\xd8";
    const auto orientation = orientationTiff(bytes);
    if (!orientation.empty()) {
        image.bytes.append("\xff\xe1\0\x22" "Exif\0\0", 10);
        image.bytes += orientation;
    }
    std::size_t pos = 2;
    bool scan = false, scanned = false;
    while (pos < bytes.size() && !cancelled) {
        auto start = pos;
        if (scan) {
            for (;;) {
                pos = bytes.find('\xff', pos);
                if (pos == bytes.npos || pos + 1 == bytes.size() || cancelled)
                    return false;
                auto nextPos = pos + 1;
                while (nextPos < bytes.size() && bytes[nextPos] == '\xff')
                    ++nextPos;
                if (nextPos == bytes.size())
                    return false;
                const auto next = static_cast<unsigned char>(bytes[nextPos]);
                if (next != 0 && (next < 0xd0 || next > 0xd7))
                    break;
                pos = nextPos + 1;
            }
            image.bytes.append(bytes.substr(start, pos - start));
            start = pos;
            scan = false;
        }
        if (bytes[pos++] != '\xff')
            return false;
        while (pos < bytes.size() && bytes[pos] == '\xff')
            ++pos;
        if (pos == bytes.size())
            return false;
        const auto marker = static_cast<unsigned char>(bytes[pos++]);
        if (marker == 0xd9) {
            if (!image.width || !image.height || !scanned || pos != bytes.size())
                return false;
            image.bytes += "\xff\xd9";
            return true;
        }
        if (bytes.size() - pos < 2)
            return false;
        const auto size = big(bytes.substr(pos, 2));
        if (size < 2 || size > bytes.size() - pos)
            return false;
        auto payload = bytes.substr(pos + 2, size - 2);
        if (marker >= 0xc0 && marker <= 0xc2) {
            if (payload.size() < 6 || image.width)
                return false;
            image.height = big(payload.substr(1, 2));
            image.width = big(payload.substr(3, 2));
        }
        if (marker == 0xe2 && payload.starts_with(std::string_view("MPF\0", 4)))
            return false;
        if ((marker >= 0xc0 && marker <= 0xc2) || marker == 0xc4 || marker == 0xdb ||
            marker == 0xdd || marker == 0xda ||
            (marker == 0xee && payload.size() == 12 && payload.starts_with("Adobe")))
            image.bytes.append(bytes.substr(start, pos + size - start));
        else if ((marker < 0xe0 || marker > 0xef) && marker != 0xfe)
            return false;
        pos += size;
        scanned = scanned || marker == 0xda;
        scan = marker == 0xda;
    }
    return false;
}
bool cleanGif(std::string_view bytes, Image &image, const std::atomic<bool> &cancelled) {
    const auto tableSize = [](unsigned char packed) {
        return packed & 0x80 ? 3U << ((packed & 7) + 1) : 0U;
    };
    if (bytes.size() < 13)
        return false;
    std::size_t pos = 13 + tableSize(bytes[10]);
    if (pos > bytes.size())
        return false;
    image.bytes.assign(bytes.substr(0, pos));
    unsigned frames = 0;
    while (pos < bytes.size() && !cancelled) {
        const auto start = pos;
        const auto marker = bytes[pos++];
        if (marker == ';') {
            image.bytes.push_back(';');
            image.animated = frames > 1;
            return frames != 0;
        }
        bool keep = false;
        if (marker == ',') {
            if (bytes.size() - pos < 9)
                return false;
            pos += 9 + tableSize(bytes[pos + 8]);
            if (pos >= bytes.size())
                return false;
            ++pos; // LZW code size
            ++frames;
            keep = true;
        } else if (marker == '!' && pos < bytes.size()) {
            const auto label = static_cast<unsigned char>(bytes[pos++]);
            if (label == 0x01) // Plain Text is a visible graphic, not removable metadata.
                return false;
            keep = label == 0xf9 && bytes.size() - pos >= 6 && bytes[pos] == 4 &&
                   bytes[pos + 5] == 0;
            keep = keep || (label == 0xff && bytes.size() - pos >= 17 && bytes[pos] == 11 &&
                            (bytes.substr(pos + 1, 11) == "NETSCAPE2.0" ||
                             bytes.substr(pos + 1, 11) == "ANIMEXTS1.0") &&
                            bytes[pos + 12] == 3 && bytes[pos + 13] == 1 && bytes[pos + 16] == 0);
        } else {
            return false;
        }
        for (;;) {
            if (pos >= bytes.size() || cancelled)
                return false;
            unsigned char n = bytes[pos++];
            if (!n)
                break;
            if (n > bytes.size() - pos)
                return false;
            pos += n;
        }
        if (keep)
            image.bytes.append(bytes.substr(start, pos - start));
    }
    return false;
}
bool cleanWebp(std::string_view bytes, Image &image, const std::atomic<bool> &cancelled) {
    auto little = [](std::string_view s) {
        std::uint32_t value = 0;
        for (auto i = s.rbegin(); i != s.rend(); ++i)
            value = (value << 8) | static_cast<unsigned char>(*i);
        return value;
    };
    auto append = [](std::string &out, std::uint32_t n) {
        for (int shift : {0, 8, 16, 24})
            out.push_back(static_cast<char>(n >> shift));
    };
    WebPBitstreamFeatures features{};
    if (WebPGetFeatures(u8(bytes), bytes.size(), &features) != VP8_STATUS_OK)
        return false;
    image.width = features.width;
    image.height = features.height;
    image.animated = features.has_animation;
    const auto orientation = orientationTiff(bytes);
    auto chunks = [&](auto &&walk, std::string_view rest, bool frame) -> bool {
        while (rest.size() >= 8 && !cancelled) {
            const auto type = rest.substr(0, 4);
            const auto size = little(rest.substr(4, 4));
            const auto padded = std::uint64_t(size) + (size & 1);
            if (padded > rest.size() - 8)
                return false;
            const auto chunk = rest.substr(0, 8 + size);
            if (type == "VP8 " || type == "VP8L" || type == "ALPH") {
                image.bytes.append(chunk);
            } else if (frame) {
                return false;
            } else if (type == "VP8X") {
                if (size != 10 || image.bytes.size() != 12)
                    return false;
                image.bytes += "VP8X";
                append(image.bytes, 10);
                image.bytes.push_back((chunk[8] & 0x12) | (orientation.empty() ? 0 : 0x08));
                image.bytes.append(3, '\0');
                image.bytes.append(chunk.substr(12, 6));
            } else if (type == "ANIM") {
                if (size != 6)
                    return false;
                image.bytes.append(chunk);
            } else if (type == "ANMF") {
                if (size < 16 || (size & 1))
                    return false;
                image.bytes.append(chunk.substr(0, 24));
                if (!walk(walk, chunk.substr(24), true))
                    return false;
            } else {
                rest.remove_prefix(8 + padded);
                continue;
            }
            if (size & 1)
                image.bytes += '\0';
            rest.remove_prefix(8 + padded);
        }
        return rest.empty() && !cancelled;
    };
    const auto declared = little(bytes.substr(4, 4));
    if (declared < 4 || declared > bytes.size() - 8)
        return false;
    image.bytes.assign(bytes.substr(0, 12));
    if (!chunks(chunks, bytes.substr(12, declared - 4), false))
        return false;
    if (!orientation.empty()) {
        if (image.bytes.compare(12, 4, "VP8X") != 0)
            return false;
        image.bytes += "EXIF";
        append(image.bytes, orientation.size());
        image.bytes += orientation;
    }
    std::string size;
    append(size, image.bytes.size() - 8);
    image.bytes.replace(4, 4, size);
    return true;
}

int openStage(StagedUpload &out) {
    char path[] = "/tmp/blast-upload-XXXXXX";
    Fd fd{mkostemp(path, O_CLOEXEC)};
    if (fd.value < 0)
        return -1;
    out.path = path;
    out.temporary = true;
    if (fchmod(fd.value, S_IRUSR | S_IWUSR))
        return -1;
    return std::exchange(fd.value, -1);
}
bool writeStageBytes(int fd, std::string_view bytes, const std::atomic<bool> &cancelled) {
    while (!bytes.empty() && !cancelled) {
        const auto n = write(fd, bytes.data(), std::min<std::size_t>(bytes.size(), 1024 * 1024));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        bytes.remove_prefix(n);
    }
    return !cancelled;
}
bool finishStage(Fd &fd, StagedUpload &out, const std::atomic<bool> &cancelled) {
    if (close(std::exchange(fd.value, -1)) || cancelled)
        return false;
    out.identity = inspectUploadFile(out.path);
    return out.identity.has_value();
}
} // namespace

namespace detail {
StagedUpload prepareUpload(UploadPreparation request, const std::atomic<bool> &cancelled) {
    auto fail = [&](std::string message) {
        StagedUpload result;
        result.error = cancelled ? "Preparation cancelled." : std::move(message);
        return result;
    };
    if (cancelled)
        return fail({});
    StagedUpload result;
    result.mime = std::move(request.mime);
    result.filename = std::move(request.filename);
    const bool imageMime = result.mime.starts_with("image/");
    const bool supportedMime = result.mime == "image/png" || result.mime == "image/jpeg" ||
                               result.mime == "image/gif" || result.mime == "image/webp";
    const auto invalidImage =
        "Could not remove metadata from this image. Open it in an image editor, export a new "
        "PNG, JPEG, GIF, or WebP, and try again.";
    auto flagOriginal = [&] {
        result.requiresOriginalConsent = true;
        result.notice = "Metadata was not removed for this format. Upload original shares the "
                        "reviewed bytes unchanged.";
    };
    if (!request.path.empty()) {
        Fd fd{open(request.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        auto current = [&] {
            struct stat now{};
            if (!request.identity || fd.value < 0 || fstat(fd.value, &now) ||
                !S_ISREG(now.st_mode))
                return false;
            const UploadFileIdentity actual{static_cast<std::uint64_t>(now.st_dev),
                                            static_cast<std::uint64_t>(now.st_ino),
                                            static_cast<std::uint64_t>(now.st_size),
                                            now.st_mtim.tv_sec, now.st_mtim.tv_nsec,
                                            now.st_ctim.tv_sec, now.st_ctim.tv_nsec};
            return actual == *request.identity &&
                   inspectUploadFile(request.path) == request.identity;
        };
        if (!current())
            return fail("The selected file changed before review; choose it again.");
        std::array<char, 12> prefix{};
        const auto count = pread(fd.value, prefix.data(), prefix.size(), 0);
        if (count < 0)
            return fail("The selected file could not be read.");
        const std::string_view magic(prefix.data(), count);
        if (format(magic) == Format::Other) {
            if (supportedMime)
                return fail(invalidImage);
            if (request.identity->size > uploadProviderLimit(UploadProvider::X0At))
                return fail("The selected file exceeds the maximum upload size.");
            if (imageMime)
                flagOriginal();
            if (result.filename.empty())
                result.filename = request.path.substr(request.path.find_last_of('/') + 1);
            Fd staged{openStage(result)};
            if (staged.value < 0)
                return fail("Could not stage the reviewed bytes privately.");
            std::array<char, 64 * 1024> buffer;
            auto remaining = request.identity->size;
            while (remaining && !cancelled) {
                const auto n = read(fd.value, buffer.data(),
                                    std::min<std::uint64_t>(remaining, buffer.size()));
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return fail("The selected file could not be read completely.");
                if (!writeStageBytes(staged.value, {buffer.data(), static_cast<std::size_t>(n)},
                                     cancelled))
                    return fail("Could not stage the reviewed bytes privately.");
                remaining -= static_cast<std::uint64_t>(n);
            }
            if (cancelled || !current())
                return fail("The selected file changed before review; choose it again.");
            if (!finishStage(staged, result, cancelled))
                return fail("Could not stage the reviewed bytes privately.");
            return result;
        }
        if (request.identity->size > maxImageBytes)
            return fail("This image is too large to prepare privately (128 MiB maximum).");
        request.bytes.resize(request.identity->size);
        std::size_t done = 0;
        while (done < request.bytes.size() && !cancelled) {
            const auto n = read(fd.value, request.bytes.data() + done,
                                std::min<std::size_t>(request.bytes.size() - done, 1024 * 1024));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return fail("The selected file could not be read completely.");
            done += n;
        }
        if (cancelled || !current())
            return fail("The selected file changed before review; choose it again.");
    }
    if (request.bytes.empty() || request.bytes.size() > maxImageBytes)
        return fail("The upload source is empty or too large to prepare privately.");
    Image image;
    const auto kind = format(request.bytes);
    const bool clean = kind == Format::Png ? cleanPng(request.bytes, image, cancelled)
                       : kind == Format::Jpeg ? cleanJpeg(request.bytes, image, cancelled)
                       : kind == Format::Gif ? cleanGif(request.bytes, image, cancelled)
                       : kind == Format::Webp ? cleanWebp(request.bytes, image, cancelled)
                                             : false;
    std::string_view outgoing = request.bytes;
    if (clean) {
        outgoing = image.bytes;
        result.mime = kind == Format::Png ? "image/png" : kind == Format::Jpeg ? "image/jpeg"
                      : kind == Format::Gif ? "image/gif" : "image/webp";
        result.filename = kind == Format::Png ? "image.png" : kind == Format::Jpeg ? "image.jpg"
                          : kind == Format::Gif ? "image.gif" : "image.webp";
        result.notice = image.animated
                            ? "Identifying metadata removed; animation kept. The preview is a still image."
                            : "Identifying metadata removed; orientation kept.";
        result.canReduce = !image.animated && std::max(image.width, image.height) > reducedEdge &&
                           image.width <= 8192 && image.height <= 8192 &&
                           std::uint64_t(image.width) * image.height <= 16ULL * 1024 * 1024;
    } else if (kind != Format::Other || supportedMime) {
        return fail(invalidImage);
    } else if (imageMime) {
        flagOriginal();
    }
    if (request.reduce) {
        if (!result.canReduce || cancelled)
            return fail("This image cannot be resized without changing its orientation or animation.");
        auto decoded = codecs::decodeRasterImage(u8(outgoing), outgoing.size());
        if (!decoded || cancelled)
            return fail("Could not resize the reviewed image.");
        const int longest = std::max(decoded->width, decoded->height);
        const int width = std::max(1, decoded->width * reducedEdge / longest);
        const int height = std::max(1, decoded->height * reducedEdge / longest);
        auto pixels = resizeToRgba(decoded->pixels.data(), decoded->width, decoded->height,
                                   ResizeSourceLayout::Rgba, width, height);
        if (pixels.empty() || cancelled)
            return fail("Could not resize the reviewed image.");
        std::uint8_t *encoded = nullptr;
        const auto n = WebPEncodeLosslessRGBA(pixels.data(), width, height, width * 4, &encoded);
        const std::unique_ptr<std::uint8_t, decltype(&WebPFree)> buffer(encoded, &WebPFree);
        if (!n || n >= outgoing.size())
            return fail("Resizing did not produce a smaller file; the previous review is unchanged.");
        image.bytes.assign(reinterpret_cast<const char *>(encoded), n);
        outgoing = image.bytes;
        result.mime = "image/webp";
        result.filename = "image.webp";
        result.notice = "Image resized to " + std::to_string(width) + " × " + std::to_string(height) +
                        "; metadata removed and orientation kept.";
        result.canReduce = false;
    }
    if (result.filename.empty()) {
        if (result.mime == "text/plain")
            result.filename = "paste.txt";
        else if (result.mime == "image/webp")
            result.filename = "image.webp";
        else
            result.filename = "attachment";
    }
    Fd staged{openStage(result)};
    if (staged.value < 0 || !writeStageBytes(staged.value, outgoing, cancelled) ||
        !finishStage(staged, result, cancelled))
        return fail("Could not stage the reviewed bytes privately.");
    return result;
}
} // namespace detail
} // namespace blast
