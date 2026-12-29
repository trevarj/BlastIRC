#include "storage.hpp"
#include "irc/protocol.hpp"
#include "irc/sts.hpp"
#include "key_bindings.hpp"
#include "spellcheck.hpp"
#include "ui/logic.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <iterator>
#include <libsecret/secret.h>
#include <limits>
#include <optional>
#include <pwd.h>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <toml++/toml.hpp>
#include <tuple>
#include <type_traits>
#include <unistd.h>
#include <utility>

namespace blast {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::system_clock;
int64_t nowSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch())
        .count();
}
[[noreturn]] void fail(const string &text) {
    throw std::runtime_error("BlastIRC storage: " + text);
}
const SecretSchema passwordSchema = {
    "io.github.trevarj.blastirc.Password",
    SECRET_SCHEMA_NONE,
    {{"reference", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
    0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
constexpr const char *serverScope = "server-pass:";
constexpr const char *identityScope = "identity-password:";

bool uploadUsesPassword(UploadProvider provider) {
    const auto token = uploadProviderToken(provider);
    return provider == UploadProvider::Custom || token == "zipline" || token == "chibisafe";
}
string uploadPasswordScope(const UploadConfig &config) {
    const auto provider = uploadUsesPassword(config.provider) ? config.provider
                                                            : UploadProvider::Custom;
    return "upload:" + string(uploadProviderToken(provider)) + ":" +
           uploadAuthority(config.customEndpoint) + ":";
}
bool passwordRefMatches(const string &reference, std::string_view scope) {
    return reference.size() == scope.size() + 36 && reference.starts_with(scope) &&
           g_uuid_string_is_valid(reference.c_str() + scope.size());
}

// libsecret cancels a prompt by asking the service to dismiss it, which can still
// wait indefinitely. Require the user to unlock the keyring before retrying instead.
struct BlastKeyringService {
    SecretService parent;
};
struct BlastKeyringServiceClass {
    SecretServiceClass parent;
};
G_DEFINE_TYPE(BlastKeyringService, blast_keyring_service, SECRET_TYPE_SERVICE)
void blast_keyring_service_init(BlastKeyringService *) {}
void blast_keyring_service_class_init(BlastKeyringServiceClass *klass) {
    klass->parent.prompt_async = [](SecretService *service, SecretPrompt *, const GVariantType *,
                                   GCancellable *cancel, GAsyncReadyCallback callback, gpointer data) {
        GTask *task = g_task_new(service, cancel, callback, data);
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                                "System keyring requires interaction.");
        g_object_unref(task);
    };
    klass->parent.prompt_finish = [](SecretService *, GAsyncResult *done, GError **error) {
        return static_cast<GVariant *>(g_task_propagate_pointer(G_TASK(done), error));
    };
}

auto keyringAttributes(const string &reference) {
    return std::unique_ptr<GHashTable, decltype(&g_hash_table_unref)>(
        secret_attributes_build(&passwordSchema, "reference", reference.c_str(), nullptr),
        g_hash_table_unref);
}

struct KeyringOperation {
    std::stop_token stop;
    gint64 deadline = 0;
    std::unique_ptr<GMainContext, decltype(&g_main_context_unref)> context{nullptr,
                                                                         g_main_context_unref};
    std::unique_ptr<SecretService, decltype(&g_object_unref)> service{nullptr, g_object_unref};

    void check() const {
        if (stop.stop_requested())
            fail("System keyring operation cancelled.");
        if (g_get_monotonic_time() >= deadline)
            fail("System keyring operation timed out. Unlock the keyring and try again.");
    }

    auto run(auto begin) {
        // One deadline across every store and verification in a save or migration.
        if (!deadline)
            deadline = g_get_monotonic_time() + 3 * G_TIME_SPAN_SECOND;
        check();

        std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancel(g_cancellable_new(),
                                                                     g_object_unref);
        std::stop_callback stopped(stop, [&] { g_cancellable_cancel(cancel.get()); });
        if (!context)
            context.reset(g_main_context_new());
        GSource *timeout = g_timeout_source_new(0);
        g_source_set_ready_time(timeout, deadline);
        g_source_set_callback(timeout, [](gpointer data) -> gboolean {
            g_cancellable_cancel(G_CANCELLABLE(data));
            return G_SOURCE_REMOVE;
        }, cancel.get(), nullptr);
        g_source_attach(timeout, context.get());

        GAsyncResult *done = nullptr;
        g_main_context_push_thread_default(context.get());
        begin(cancel.get(), [](GObject *, GAsyncResult *result, gpointer data) {
            *static_cast<GAsyncResult **>(data) = G_ASYNC_RESULT(g_object_ref(result));
        }, &done);
        while (!done)
            g_main_context_iteration(context.get(), TRUE);
        g_main_context_pop_thread_default(context.get());
        g_source_destroy(timeout);
        g_source_unref(timeout);
        std::unique_ptr<GAsyncResult, decltype(&g_object_unref)> result(done, g_object_unref);
        check();
        return result;
    }

    SecretService *getService() {
        if (!service) {
            const auto result = run([](auto cancel, auto done, auto data) {
                secret_service_open(blast_keyring_service_get_type(), nullptr,
                                    SECRET_SERVICE_OPEN_SESSION, cancel, done, data);
            });
            service.reset(secret_service_open_finish(result.get(), nullptr));
            if (!service)
                fail("Could not open the system keyring. Unlock or start it and try again.");
        }
        return service.get();
    }
};

string keyringPassword(KeyringOperation &operation, const string &reference,
                      std::string_view scope, const char *label) {
    if (!passwordRefMatches(reference, scope))
        fail(string(label) + " is not stored for this account or upload host. Re-enter it in "
                             "Settings and save.");
    auto *service = operation.getService();
    const auto attributes = keyringAttributes(reference);
    const auto result = operation.run([&](auto cancel, auto done, auto data) {
        secret_service_lookup(service, &passwordSchema, attributes.get(), cancel, done, data);
    });
    GError *error = nullptr;
    std::unique_ptr<SecretValue, decltype(&secret_value_unref)> value(
        secret_service_lookup_finish(service, result.get(), &error), secret_value_unref);
    g_clear_error(&error);
    if (!value)
        fail(string(label) + " is missing or locked in the system keyring. Unlock the keyring "
                             "and retry, or re-enter the password in Settings and save.");
    gsize length = 0;
    const char *bytes = secret_value_get(value.get(), &length);
    if (length == 0 || length > 16384 || std::memchr(bytes, '\0', length))
        fail(string(label) + " is invalid in the system keyring. Re-enter it in Settings.");
    return string(bytes, length);
}

struct PasswordWrites {
    explicit PasswordWrites(KeyringOperation &operation) : keyring(operation) {}
    KeyringOperation &keyring;

    struct Change {
        string *password, *reference;
        string next;
    };
    vector<Change> changes;

    const string &stage(string &password, string &reference, std::string_view scope,
                        const char *label) {
        if (password.empty())
            return reference;
        auto *service = keyring.getService();
        std::unique_ptr<char, decltype(&g_free)> uuid(g_uuid_string_random(), g_free);
        string next(scope);
        next += uuid.get();
        std::unique_ptr<SecretValue, decltype(&secret_value_unref)> value(
            secret_value_new(password.data(), password.size(), "application/octet-stream"),
            secret_value_unref);
        const auto attributes = keyringAttributes(next);
        const auto result = keyring.run([&](auto cancel, auto done, auto data) {
            secret_service_store(service, &passwordSchema, attributes.get(),
                                 SECRET_COLLECTION_DEFAULT, label, value.get(), cancel, done, data);
        });
        GError *error = nullptr;
        const bool stored = secret_service_store_finish(service, result.get(), &error);
        g_clear_error(&error);
        if (!stored || keyringPassword(keyring, next, scope, label) != password)
            fail(string("Could not verify ") + label + " in the system keyring. Unlock or start "
                 "the keyring and try saving again.");
        return changes.emplace_back(&password, &reference, std::move(next)).next;
    }

    void commit() {
        for (auto &[password, reference, next] : changes) {
            *reference = std::move(next);
            password->clear();
        }
    }
};
[[noreturn]] void systemFail(const string &operation, const fs::path &path) {
    const int error = errno;
    fail(operation + " " + path.string() + ": " + std::strerror(error));
}
fs::path homeDirectory() {
    if (const char *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return home;
    const passwd *account = getpwuid(geteuid());
    if (account && account->pw_dir && fs::path(account->pw_dir).is_absolute())
        return account->pw_dir;
    fail("cannot determine home directory; set HOME or XDG_CONFIG_HOME and XDG_DATA_HOME");
}
fs::path xdgDirectory(const char *variable, const char *fallback) {
    if (const char *value = std::getenv(variable); value && fs::path(value).is_absolute())
        return fs::path(value) / "blastirc";
    return homeDirectory() / fallback / "blastirc";
}
void privateDirectory(const fs::path &path) {
    std::error_code error;
    fs::create_directories(path, error);
    if (error)
        fail("create directory " + path.string() + ": " + error.message());
    if (::chmod(path.c_str(), 0700) != 0)
        systemFail("secure directory", path);
}
void closeChecked(int fd, const fs::path &path) {
    if (::close(fd) != 0)
        systemFail("close", path);
}
struct WriterLock {
    int fd = -1;
    ~WriterLock() {
        if (fd >= 0)
            ::close(fd);
    }
    void lock(const fs::path &path) {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0)
            systemFail("open writer lock", path);
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EWOULDBLOCK)
                fail("Another BlastIRC window is already using this profile.");
            systemFail("lock profile writer", path);
        }
    }
};
bool samePrivateFile(const fs::path &path, std::string_view content) {
    struct stat entry{};
    if (::lstat(path.c_str(), &entry) != 0 || !S_ISREG(entry.st_mode) || entry.st_nlink != 1)
        return false;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat before{};
    bool same = ::fstat(fd, &before) == 0 && entry.st_dev == before.st_dev &&
                entry.st_ino == before.st_ino && S_ISREG(before.st_mode) && before.st_nlink == 1 &&
                before.st_uid == ::geteuid() && (before.st_mode & 07777) == 0600 &&
                std::cmp_equal(before.st_size, content.size());
    char chunk[4096];
    while (same) {
        const auto size = content.empty() ? 1 : std::min(content.size(), sizeof chunk);
        const auto length = ::read(fd, chunk, size);
        if (length < 0 && errno == EINTR)
            continue;
        if (content.empty()) {
            same = length == 0;
            break;
        }
        same = length > 0 && std::memcmp(chunk, content.data(), static_cast<size_t>(length)) == 0;
        if (same)
            content.remove_prefix(static_cast<size_t>(length));
    }
    // Do not trust a match against a file replaced or edited during the comparison.
    struct stat after{};
    if (same)
        same = ::lstat(path.c_str(), &after) == 0 && before.st_dev == after.st_dev &&
               before.st_ino == after.st_ino && after.st_nlink == 1 &&
               before.st_uid == after.st_uid && before.st_mode == after.st_mode &&
               before.st_size == after.st_size && before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
               before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
               before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
               before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    return ::close(fd) == 0 && same;
}
void syncDirectory(const fs::path &path) {
    const int directory = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0)
        systemFail("open directory", path);
    const int synced = ::fsync(directory);
    const int error = errno;
    ::close(directory);
    if (synced != 0) {
        errno = error;
        systemFail("sync directory", path);
    }
}
void atomicWrite(const fs::path &path, const string &content, bool &directorySyncPending) {
    if (samePrivateFile(path, content)) {
        if (directorySyncPending) {
            syncDirectory(path.parent_path());
            directorySyncPending = false;
        }
        return;
    }
    string pattern = path.string() + ".tmp.XXXXXX";
    vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    int fd = ::mkstemp(name.data());
    if (fd < 0)
        systemFail("create temporary file for", path);
    const fs::path temporary(name.data());
    try {
        if (::fchmod(fd, 0600) != 0)
            systemFail("secure", temporary);
        size_t offset = 0;
        while (offset < content.size()) {
            const auto length = ::write(fd, content.data() + offset, content.size() - offset);
            if (length < 0) {
                if (errno == EINTR)
                    continue;
                systemFail("write", temporary);
            }
            if (length == 0)
                fail("short write to " + temporary.string());
            offset += static_cast<size_t>(length);
        }
        if (::fsync(fd) != 0)
            systemFail("sync", temporary);
        const int toClose = fd;
        fd = -1;
        closeChecked(toClose, temporary);
        if (::rename(temporary.c_str(), path.c_str()) != 0)
            systemFail("replace", path);
    } catch (...) {
        if (fd >= 0)
            ::close(fd);
        ::unlink(temporary.c_str());
        throw;
    }
    directorySyncPending = true;
    syncDirectory(path.parent_path());
    directorySyncPending = false;
}
void removeConfigFile(const fs::path &path) {
    const auto parent = path.parent_path();
    const auto filename = path.filename();
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        if (errno == ENOENT)
            return;
        systemFail("open directory to remove", path);
    }
    int error = 0;
    const char *operation = "remove";
    if (::unlinkat(directory, filename.c_str(), 0) != 0 && errno != ENOENT) {
        error = errno;
    } else {
        operation = "sync directory after removal of";
        int result;
        do {
            result = ::fsync(directory);
        } while (result != 0 && errno == EINTR);
        if (result != 0)
            error = errno;
    }
    ::close(directory);
    if (error) {
        errno = error;
        systemFail(operation, path);
    }
}
void databaseCheck(sqlite3 *db, int code, const char *operation) {
    if (code != SQLITE_OK)
        fail(string(operation) + ": " + sqlite3_errmsg(db));
}
void execute(sqlite3 *db, const char *sql) {
    char *error = nullptr;
    const int result = sqlite3_exec(db, sql, nullptr, nullptr, &error);
    if (result != SQLITE_OK) {
        const string detail = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        fail("database: " + detail);
    }
}
void checkpoint(sqlite3 *db, int mode, const char *operation) {
    databaseCheck(db, sqlite3_wal_checkpoint_v2(db, nullptr, mode, nullptr, nullptr), operation);
}
struct Statement {
    sqlite3 *db;
    sqlite3_stmt *statement = nullptr;
    Statement(sqlite3 *connection, const char *sql) : db(connection) {
        databaseCheck(db, sqlite3_prepare_v2(db, sql, -1, &statement, nullptr),
                      "prepare database query");
    }
    ~Statement() { sqlite3_finalize(statement); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;
    void bind(int index, std::string_view value) {
        if (value.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
            fail("database value is too large");
        databaseCheck(db,
                      sqlite3_bind_text(statement, index, value.empty() ? "" : value.data(),
                                        static_cast<int>(value.size()), SQLITE_TRANSIENT),
                      "bind text");
    }
    void bind(int index, int64_t value) {
        databaseCheck(db, sqlite3_bind_int64(statement, index, value), "bind integer");
    }
    void null(int index) { databaseCheck(db, sqlite3_bind_null(statement, index), "bind null"); }
    void reset() { databaseCheck(db, sqlite3_reset(statement), "reset database query"); }
    bool step() {
        const int result = sqlite3_step(statement);
        if (result == SQLITE_ROW)
            return true;
        if (result == SQLITE_DONE)
            return false;
        fail("database query: " + string(sqlite3_errmsg(db)));
    }
    std::string_view textView(int index) const {
        const auto *data = sqlite3_column_text(statement, index);
        return data ? std::string_view(reinterpret_cast<const char *>(data),
                                       sqlite3_column_bytes(statement, index))
                    : std::string_view{};
    }
    string text(int index) const { return string(textView(index)); }
    int64_t integer(int index) const { return sqlite3_column_int64(statement, index); }
};
string chatSummaryId(int64_t sequence) {
    return "local:summary:" + std::to_string(sequence);
}
std::optional<int64_t> localSequence(std::string_view id) {
    if (!id.starts_with("local:"))
        return {};
    int64_t sequence = 0;
    const char *start = id.data() + 6;
    const char *end = id.data() + id.size();
    const auto parsed = std::from_chars(start, end, sequence);
    if (parsed.ec != std::errc{} || parsed.ptr != end || sequence <= 0)
        return {};
    return sequence;
}
Storage::ReadPosition storedReadPosition(const Statement &row) {
    return {row.integer(0), row.integer(1), row.integer(2), row.integer(3)};
}
std::optional<Storage::ReadPosition> timestampReadPosition(std::string_view marker) {
    if (const auto time = irc::parseTimestampParts(marker)) {
        constexpr auto max = std::numeric_limits<int64_t>::max();
        return Storage::ReadPosition{time->seconds, time->nanoseconds, max, max};
    }
    return {};
}
Message storedMessage(sqlite3 *db, const Statement &query, bool sourceRow = true) {
    Message message;
    message.storageSequence = query.integer(0);
    message.orderingTimestamp = query.integer(17);
    message.historyOrder = query.integer(18);
    message.id = query.text(1);
    message.nick = query.text(2);
    message.text = query.text(3);
    message.time = query.text(4);
    message.reply = query.text(5);
    message.label = query.text(6);
    message.timestamp = query.integer(7);
    message.own = query.integer(8) != 0;
    message.pending = query.integer(9) != 0;
    message.deleted = query.integer(10) != 0;
    message.mention = query.integer(11) != 0;
    message.mentionNick = query.text(19);
    if (sourceRow)
        message.previewOrigin = static_cast<PreviewOrigin>(query.integer(20));
    message.action = query.integer(12) != 0;
    message.presence = query.integer(13) != 0;
    message.activity = static_cast<ActivityKind>(query.integer(15));
    message.activityTarget = query.text(16);
    if (message.own) {
        if (query.integer(14) == 2)
            message.sendStatus = SendStatus::Sent;
        else if (query.integer(14) != 0)
            message.sendStatus = SendStatus::Unknown;
        else if (!message.presence)
            message.sendStatus = SendStatus::Confirmed;
    }
    message.history = true; // Restored rows never replay live animations or sounds.
    if (!message.deleted) {
        Statement reactions(
            db, "SELECT emoji,nick FROM reactions WHERE message=? ORDER BY emoji,ordinal");
        reactions.bind(1, query.integer(0));
        while (reactions.step())
            message.reactions[reactions.text(0)].push_back(reactions.text(1));
    }
    return message;
}
std::optional<HistoryCursor> latestStoredHistoryBoundary(sqlite3 *db, const string &buffer) {
    Statement query(
        db, "SELECT COALESCE(id,'local:' || seq),time FROM messages WHERE buffer=? AND pending=0 "
            "AND presence=0 "
            "AND ((COALESCE(id,'')<>'' AND substr(id,1,6) NOT IN ('local:','local-')) OR time<>'') "
            "ORDER BY sort_time DESC,server_nanoseconds(time) DESC,tie_order DESC,seq DESC");
    query.bind(1, buffer);
    while (query.step()) {
        HistoryCursor cursor{query.text(0), query.text(1)};
        const bool usableId = !cursor.id.empty() && !cursor.id.starts_with("local:") &&
                              !cursor.id.starts_with("local-");
        if (usableId || irc::parseTimestampParts(cursor.time))
            return cursor;
    }
    return {};
}
struct Transaction {
    sqlite3 *db;
    bool committed = false, nested;
    explicit Transaction(sqlite3 *connection)
        : db(connection), nested(!sqlite3_get_autocommit(connection)) {
        execute(db, nested ? "SAVEPOINT storage_write" : "BEGIN IMMEDIATE");
    }
    ~Transaction() {
        if (!committed)
            sqlite3_exec(db,
                         nested ? "ROLLBACK TO storage_write; RELEASE storage_write" : "ROLLBACK",
                         nullptr, nullptr, nullptr);
    }
    void commit() {
        execute(db, nested ? "RELEASE storage_write" : "COMMIT");
        committed = true;
    }
};
[[noreturn]] void invalid(const string &key, const string &expectation) {
    fail("invalid configuration '" + key + "': expected " + expectation);
}
const toml::table *table(const toml::table &parent, const char *key) {
    const auto *node = parent.get(key);
    if (!node)
        return nullptr;
    const auto *result = node->as_table();
    if (!result)
        invalid(key, "a table");
    return result;
}
template <class T> void field(const toml::table &source, const char *key, T &destination) {
    if (const auto *node = source.get(key)) {
        const auto value = node->value<T>();
        if (!value)
            invalid(key, "a value of the correct type");
        destination = *value;
    }
}
template <class T> void exactField(const toml::table &source, const char *key, T &destination) {
    if (const auto *node = source.get(key)) {
        const bool correct = std::is_same_v<T, string> ? node->is_string()
                             : std::is_same_v<T, bool> ? node->is_boolean()
                                                       : node->is_integer();
        if (!correct)
            invalid(key, "a value of the exact TOML type");
        field(source, key, destination);
    }
}
vector<string> stringArray(const toml::node &node, const string &key) {
    const auto *values = node.as_array();
    if (!values)
        invalid(key, "an array of strings");
    vector<string> result;
    for (const auto &value : *values) {
        const auto text = value.value<string>();
        if (!text)
            invalid(key, "an array of strings");
        result.push_back(*text);
    }
    return result;
}
void stringMap(const toml::table &source, const char *key, map<string, string> &destination,
               const char *excluded = nullptr, const char *excludedAlso = nullptr) {
    if (const auto *values = table(source, key)) {
        for (const auto &[name, value] : *values) {
            if ((excluded && name.str() == excluded) ||
                (excludedAlso && name.str() == excludedAlso))
                continue;
            auto text = value.value<string>();
            if (!text)
                invalid(string(key) + "." + string(name.str()), "a string");
            destination[string(name.str())] = *text;
        }
    }
}
void schemaVersion(const toml::table &source) {
    int version = 1;
    field(source, "schema_version", version);
    if (version != 1)
        invalid("schema_version", "1 (configuration was not modified)");
}
string peopleModeName(SidebarMode mode) {
    const auto token = sidebarModeToken(mode);
    if (!token.empty())
        return string(token);
    invalid("workspace.people_mode", "expanded, compact, or hidden");
}
PresenceMode presenceMode(const string &text, const string &key, bool channel = false) {
    if (text == "all")
        return PresenceMode::All;
    if (text == "smart")
        return PresenceMode::Smart;
    if (text == "hidden")
        return PresenceMode::Hidden;
    if (channel && text == "global")
        return PresenceMode::Global;
    invalid(key, channel ? "all, smart, hidden, or global" : "all, smart, or hidden");
}
string presenceName(PresenceMode value) {
    switch (value) {
    case PresenceMode::All:
        return "all";
    case PresenceMode::Smart:
        return "smart";
    case PresenceMode::Hidden:
        return "hidden";
    case PresenceMode::Global:
        return "global";
    }
    invalid("presence", "a valid presence mode");
}
string fxName(FxLevel value) {
    switch (value) {
    case FxLevel::Off:
        return "off";
    case FxLevel::Subtle:
        return "subtle";
    case FxLevel::Full:
        return "full";
    }
    invalid("fx", "a valid FX level");
}
string sendMotionName(SendMotion value) {
    switch (value) {
    case SendMotion::None:
        return "none";
    case SendMotion::Flight:
        return "flight";
    case SendMotion::Rise:
        return "rise";
    case SendMotion::Pop:
        return "pop";
    case SendMotion::Slide:
        return "slide";
    case SendMotion::IonBreach:
        return "ion_breach";
    }
    invalid("appearance.send_motion", "none, flight, rise, pop, or slide");
}
string sendRevealName(SendReveal value) {
    switch (value) {
    case SendReveal::None:
        return "none";
    case SendReveal::Fade:
        return "fade";
    }
    invalid("appearance.send_reveal", "none or fade");
}
SendMotion motionValue(const string &token, const char *key, bool incoming = false) {
    if (token == "drift")
        return SendMotion::Rise;
    for (auto motion : {SendMotion::None, SendMotion::Flight, SendMotion::Rise, SendMotion::Pop,
                        SendMotion::Slide, SendMotion::IonBreach})
        if (token == sendMotionName(motion) &&
            motion != (incoming ? SendMotion::Flight : SendMotion::IonBreach))
            return motion;
    invalid(key, incoming ? "none, rise, pop, slide, or ion_breach"
                          : "none, flight, rise, pop, or slide");
}
SendReveal revealValue(const string &token, const char *key) {
    if (token == "pixels")
        return SendReveal::None;
    for (auto reveal : {SendReveal::None, SendReveal::Fade})
        if (token == sendRevealName(reveal))
            return reveal;
    invalid(key, "none or fade");
}
string foolDisplayName(FoolDisplay value, const char *key = "appearance.fool_display") {
    switch (value) {
    case FoolDisplay::Minimized:
        return "minimized";
    case FoolDisplay::Blurred:
        return "blurred";
    case FoolDisplay::Dimmed:
        return "dimmed";
    case FoolDisplay::Hidden:
        return "hidden";
    case FoolDisplay::Shown:
        // Fully shown is a per-buffer effective policy, never a global preference.
        break;
    }
    invalid(key, "minimized, blurred, dimmed, or hidden");
}
FoolDisplay foolDisplayValue(std::string_view token, const char *key) {
    for (auto style :
         {FoolDisplay::Minimized, FoolDisplay::Blurred, FoolDisplay::Dimmed, FoolDisplay::Hidden})
        if (token == foolDisplayName(style))
            return style;
    invalid(key, "minimized, blurred, dimmed, or hidden");
}
string previewModeName(PreviewMode value) {
    switch (value) {
    case PreviewMode::Off:
        return "off";
    case PreviewMode::Click:
        return "click";
    case PreviewMode::Automatic:
        return "automatic";
    }
    invalid("previews", "off, click, or automatic");
}
void previewModeField(const toml::table &row, const char *key, PreviewMode &value) {
    string token = previewModeName(value);
    exactField(row, key, token);
    for (auto mode : {PreviewMode::Off, PreviewMode::Click, PreviewMode::Automatic})
        if (token == previewModeName(mode)) {
            value = mode;
            return;
        }
    invalid("previews." + string(key), "off, click, or automatic");
}
constexpr std::pair<MessageLayout, const char *> messageLayoutTokens[] = {
    {MessageLayout::Bubbles, "bubbles"},
    {MessageLayout::Irc, "irc"},
    {MessageLayout::Stacked, "stacked"},
};
MessageLayout messageLayoutValue(const toml::node &node, const char *key,
                                 std::string_view suffix = {}) {
    if (const auto token = node.value<std::string_view>())
        for (const auto &[layout, name] : messageLayoutTokens)
            if (*token == name)
                return layout;
    invalid(string(key).append(suffix), "bubbles, irc, or stacked");
}
const char *messageLayoutName(MessageLayout value, const char *key, std::string_view suffix = {}) {
    for (const auto &[layout, token] : messageLayoutTokens)
        if (value == layout)
            return token;
    invalid(string(key).append(suffix), "a valid message layout");
}
void range(float value, float low, float high, const char *name) {
    if (!std::isfinite(value) || value < low || value > high)
        invalid(name,
                "a finite number in [" + std::to_string(low) + ", " + std::to_string(high) + "]");
}
void validate(const Settings &settings) {
    if (const auto error = validateUploadConfig(settings.uploads); !error.empty())
        invalid("uploads", error);
    if (!(tokenUploadProvider(settings.uploads.provider) && settings.uploads.customEndpoint.empty()) &&
        !safeUploadUrl(settings.uploads.customEndpoint))
        invalid("uploads.custom_endpoint", "an HTTPS URL without credentials or controls");
    if (settings.uploads.password.find('\0') != string::npos ||
        settings.uploads.password.size() > 16384)
        invalid("uploads.password", "a password without NUL, at most 16384 bytes");
    if (settings.uploads.maxBytes % (1024 * 1024) != 0)
        invalid("uploads.size_limit_mib", "a whole number of MiB");
    fxName(settings.fx);
    motionValue(sendMotionName(settings.sendMotion), "appearance.send_motion");
    sendRevealName(settings.sendReveal);
    motionValue(sendMotionName(settings.incomingMotion), "appearance.incoming_motion", true);
    sendRevealName(settings.incomingReveal);
    range(settings.incomingDurationMs, 100, 2000, "appearance.incoming_duration_ms");
    foolDisplayName(settings.foolDisplay);
    for (const auto &rule : settings.foolRules) {
        if (rule.nick.empty())
            invalid("fools.rules.nick", "a nonempty nickname");
        if (rule.display)
            foolDisplayName(*rule.display, "fools.rules.display");
    }
    if (settings.messageWrapColumns < 0 || settings.messageWrapColumns > 1000)
        invalid("appearance.message_wrap_columns", "an integer from 0 through 1000");
    previewModeName(settings.linkPreviews);
    previewModeName(settings.imagePreviews);
    previewModeName(settings.mediaPreviews);
    if (settings.previewMaxHeight < 64 || settings.previewMaxHeight > 240)
        invalid("previews.max_height", "an integer from 64 through 240");
    if (settings.previewMediaMaxMiB < 1 || settings.previewMediaMaxMiB > 512)
        invalid("previews.media_max_mib", "an integer from 1 through 512");
    if (settings.previewMediaMaxSeconds < 1 || settings.previewMediaMaxSeconds > 7200)
        invalid("previews.media_max_seconds", "an integer from 1 through 7200");
    const auto &recent = settings.recentInsertText;
    if (recent.size() > recentInsertTextLimit ||
        !std::ranges::all_of(recent, validInsertTextId))
        invalid("presentation.recent_insert_text", "at most eight stable insert text IDs");
    for (auto it = recent.begin(); it != recent.end(); ++it)
        if (std::find(recent.begin(), it, *it) != it)
            invalid("presentation.recent_insert_text", "unique insert text IDs");
    peopleModeName(settings.peopleMode);
    if (settings.presence == PresenceMode::Global)
        invalid("presence.mode", "all, smart, or hidden");
    presenceName(settings.presence);
    if (settings.idleAwayMinutes < 0 || settings.idleAwayMinutes > 1440)
        invalid("desktop.idle_away_minutes", "an integer from 0 through 1440");
    const auto asciiAlnum = [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    };
    const auto &language = settings.spellcheckLanguage;
    if (language != Spellcheck::allLanguages &&
        (language.empty() || !asciiAlnum(language.front()) ||
         !std::all_of(language.begin(), language.end(),
                      [&](unsigned char c) { return asciiAlnum(c) || c == '_' || c == '-'; })))
        invalid("composer.spellcheck_language",
                "auto, *, or a dictionary basename (letters, digits, _ or -)");
    if (static_cast<std::size_t>(settings.typedFormatting) >= typedFormattingNames.size())
        invalid("composer.typed_formatting", "off, markdown, or all");
    if (!std::ranges::all_of(settings.spellcheckDictionaryPaths, Spellcheck::validDictionaryPath))
        invalid("composer.spellcheck_dictionary_paths", "absolute paths without NUL, CR, or LF");
    if (settings.cursorShape != "line" && settings.cursorShape != "box" &&
        settings.cursorShape != "underline")
        invalid("cursor.shape", "line, box, or underline");
    if (settings.cursorBlink != "off" && settings.cursorBlink != "step" &&
        settings.cursorBlink != "smooth")
        invalid("cursor.blink", "off, step, or smooth");
    if (settings.cursorSmoothBlinkMs < cursorSmoothBlinkMinMs ||
        settings.cursorSmoothBlinkMs > cursorSmoothBlinkMaxMs)
        invalid("cursor.smooth_blink_ms", "an integer from 200 through 5000");
    if (std::ranges::find(cursorTrailStyleIds, settings.cursorTrailStyle) ==
        cursorTrailStyleIds.end())
        invalid("cursor.trail_style",
                "classic, motion-blur, blaze, lightning, railgun, torpedo, or pixiedust");
    range(settings.opacity, 0, 1, "appearance.opacity");
    range(settings.scale, .7f, 2.f, "appearance.scale");
    range(settings.messageScale, .7f, 2.f, "appearance.message_scale");
    if (settings.chatAppearance.spacing < messageSpacingMin ||
        settings.chatAppearance.spacing > messageSpacingMax)
        invalid("appearance.message_spacing", "an integer from -3 through 24");
    if (std::ranges::find(chatDateFormats, settings.chatAppearance.dateFormat,
                          &ChatDateFormat::id) == std::end(chatDateFormats))
        invalid("appearance.date_divider_format", "long, iso, day-first, or month-first");
    for (const auto &[weight, name] :
         {std::pair{settings.uiFontWeight, "appearance.ui_font_weight"},
          std::pair{settings.messageFontWeight, "appearance.message_font_weight"}})
        if (weight != 300 && weight != 400 && weight != 500 && weight != 600 && weight != 700)
            invalid(name, "300, 400, 500, 600, or 700");
    range(settings.masterVolume, 0, 1, "audio.master_volume");
    range(settings.typingPitch, -Settings::typingPitchLimit, Settings::typingPitchLimit,
          "audio.typing_pitch");
    range(settings.gravity, -10000, 10000, "physics.gravity");
    range(settings.drag, 0, 1000, "physics.drag");
    range(settings.shake, 0, 100, "physics.shake");
    if (settings.retentionDays < 0 || settings.retentionDays > 365000)
        invalid("history.retention_days", "an integer from 0 through 365000");
    if (settings.maxMessages < 1)
        invalid("history.max_messages", "a positive integer");
    for (const auto &[name, cue] : settings.cues) {
        range(cue.volume, 0, 1, ("audio.cues." + name + ".volume").c_str());
        range(cue.pitch, .05f, 8, ("audio.cues." + name + ".pitch").c_str());
    }
    for (const auto &[name, mode] : settings.channelPresence) {
        (void)name;
        presenceName(mode);
    }
    if (settings.nickPalette != "THEME" && settings.nickPalette != "CLASSIC" &&
        settings.nickPalette != "VIVID")
        invalid("appearance.nick_palette", "THEME, CLASSIC, or VIVID");
    if (settings.avatarStyle != "sprite" && settings.avatarStyle != "monogram" &&
        settings.avatarStyle != "initials" && settings.avatarStyle != "none")
        invalid("appearance.avatar_style", "sprite, monogram, initials, or none");
    if (settings.themeSource != "auto" && settings.themeSource != "builtin" &&
        settings.themeSource != "noctalia")
        invalid("appearance.theme_source", "auto, builtin, or noctalia");
    if (settings.pitchVariation != "natural" && settings.pitchVariation != "musical" &&
        settings.pitchVariation != "fixed")
        invalid("audio.pitch_variation", "natural, musical, or fixed");
}
bool profileToken(std::string_view value) {
    return !value.empty() && value.front() != ':' &&
           std::none_of(value.begin(), value.end(),
                        [](unsigned char c) { return c <= 32 || c == 127; });
}
bool profileAddress(std::string_view value) {
    return value.size() <= 253 && std::none_of(value.begin(), value.end(),
                                               [](unsigned char c) { return c <= 32 || c == 127; });
}
bool profileFraming(std::string_view value) {
    return value.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos;
}
bool profileTrailing(std::string_view value) {
    return value.empty() || value.front() == ':' || value.find(' ') != std::string_view::npos;
}
std::string_view identityFieldsError(const Identity &identity) {
    if (identity.name.empty())
        return "Identity profile names are required.";
    if (!irc::validNickname(identity.nick))
        return "Choose a nickname without spaces, controls or IRC separators (maximum 505 bytes).";
    if (identity.backupNicks.size() > 10 ||
        std::ranges::any_of(identity.backupNicks,
                            [](const auto &nick) { return !irc::validNickname(nick); }))
        return "Choose at most ten valid backup nicknames.";
    if (!profileToken(identity.username) || identity.username.size() > 512)
        return "Username must be a nonempty IRC token without spaces or controls.";
    if (profileFraming(identity.realname) || identity.realname.size() > 4096)
        return "Real name cannot contain NUL or line breaks.";
    if (10 + identity.username.size() + identity.realname.size() +
            (profileTrailing(identity.realname) ? 1 : 0) >
        510)
        return "Username and real name are too long for the initial IRC USER message.";
    if (identity.password.size() > 16384 || identity.password.find('\0') != string::npos)
        return "The SASL password cannot contain NUL or exceed 16384 bytes.";
    if (identity.certificate.find('\0') != string::npos || identity.key.find('\0') != string::npos)
        return "Certificate and private-key file paths cannot contain NUL.";
    return {};
}
const TlsCertificate *matchedCertificate(const ServerConfig &server) {
    const auto &pin = server.trustedCertificate;
    return server.tls && pin && pin->matches(server.host, server.port) ? &*pin : nullptr;
}
std::string_view serverFieldsError(const ServerConfig &server, const Identity *identity) {
    if (server.name.empty() || (server.host.empty() && server.sojuParent.empty()))
        return "Network name and address are required.";
    if (!profileAddress(server.host))
        return "The server address cannot contain spaces or controls, or exceed 253 bytes.";
    if (server.port < 1 || server.port > 65535)
        return "Port must be between 1 and 65535.";
    if (server.proxy) {
        if (!server.sojuParent.empty())
            return "Soju children inherit the proxy from their account.";
        if (!irc::proxyHostValid(server.host))
            return "An IRC origin reached through a proxy must be a hostname or IP address.";
        if (const auto error = irc::proxyConfigError(*server.proxy); !error.empty())
            return error;
    }
    if (!identity)
        return "Choose an existing identity for this network.";
    if (server.sojuAccount && identity->username.find('/') != string::npos)
        return "A soju control account requires a base username without a /network selector.";
    if (server.sasl != "" && server.sasl != "PLAIN" && server.sasl != "EXTERNAL")
        return "server.sasl must be empty, PLAIN, or EXTERNAL.";
    if (server.sasl == "EXTERNAL" && (!server.tls || identity->certificate.empty()))
        return "EXTERNAL requires TLS and a certificate; its PEM may also contain the private key.";
    if (profileFraming(server.password) || server.password.size() > 16384)
        return "The server password cannot contain NUL or line breaks.";
    if (!server.password.empty() &&
        5 + server.password.size() + (profileTrailing(server.password) ? 1 : 0) > 510)
        return "The server password is too long for the initial IRC PASS message.";
    const std::string_view bouncer = server.bouncer;
    if (bouncer != "none" && bouncer != "soju" && bouncer != "znc" &&
        !(bouncer.starts_with("soju:") && bouncer.size() <= 5 + 497 &&
          profileToken(bouncer.substr(5))))
        return "server.bouncer must be none, soju, znc, or a soju network binding.";
    if (server.sojuAccount && (server.bouncer != "soju" || !server.sojuParent.empty()))
        return "A soju account must be an unbound soju control profile.";
    if (server.sojuParent.empty() != server.sojuNetworkId.empty())
        return "A soju child requires both parent profile and remote network ID.";
    if (!server.sojuNetworkId.empty() && !profileToken(server.sojuNetworkId))
        return "A soju remote network ID must be an IRC token.";
    if (!server.sojuParent.empty() &&
        (server.bouncer != "soju:" + server.sojuNetworkId || !server.password.empty() ||
         !server.passwordRef.empty()))
        return "Soju children must bind their remote ID and inherit credentials without stored "
               "passwords.";
    if (const auto &pin = server.trustedCertificate) {
        if (!server.sojuParent.empty())
            return "Soju children cannot store server.trusted_certificate.";
        if (pin->host.empty() || !profileAddress(pin->host) || pin->port < 1 || pin->port > 65535)
            return "server.trusted_certificate requires a host and port from 1 through 65535.";
        if (pin->sha256.size() != 64 ||
            pin->sha256.find_first_not_of("0123456789abcdef") != string::npos)
            return "server.trusted_certificate.sha256 must be 64 lowercase hexadecimal digits.";
    }
    if (!server.sojuTrustedFileHost.empty() &&
        (server.sojuTrustedFileHost.find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != string::npos ||
         server.sojuTrustedFileHost.front() == '.' || server.sojuTrustedFileHost.back() == '.'))
        return "Trusted file host must be one exact hostname without scheme, path or port.";
    for (const auto &[key, value] : server.profile)
        if (value.size() > 450 || !validProfileField(key, value))
            return "Use a short display name, an HTTPS avatar URL, a hex color, and a time zone "
                   "such as Europe/Berlin.";
    for (const auto &channel : server.channels)
        if (profileFraming(channel))
            return "Auto-join channels cannot contain NUL or line breaks.";
    return {};
}
void validateProfiles(const Model &model) {
    std::map<std::string_view, const Identity *> identities;
    set<std::string_view> servers;
    for (const auto &identity : model.identities) {
        if (identity.name.empty() || !identities.emplace(identity.name, &identity).second)
            invalid("identity.name", "a nonempty unique profile name");
        if (const auto error = identityFieldsError(identity); !error.empty())
            fail("invalid configuration 'identity': " + string(error));
    }
    for (const auto &server : model.servers) {
        if (server.name.empty() || !servers.insert(server.name).second)
            invalid("server.name", "a nonempty unique network name");
        const ServerConfig *endpoint = &server;
        if (!server.sojuParent.empty()) {
            const auto parent =
                std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &entry) {
                    return entry.name == server.sojuParent && entry.sojuAccount;
                });
            if (parent == model.servers.end())
                invalid("server.soju_parent", "an existing soju account profile");
            endpoint = &*parent;
        }
        const auto identity = identities.find(endpoint->identity);
        if (identity == identities.end())
            invalid("server.identity", "the name of an existing identity profile");
        if (const auto error = serverFieldsError(server, identity->second); !error.empty())
            fail("invalid configuration 'server': " + string(error));
        if (!server.sojuParent.empty()) {
            const auto parent =
                std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &entry) {
                    return entry.name == server.sojuParent && entry.sojuAccount;
                });
            if (parent == model.servers.end())
                invalid("server.soju_parent", "an existing soju account profile");
            if (server.name == server.sojuParent)
                invalid("server.soju_parent", "a different parent profile");
            for (const auto &other : model.servers)
                if (&other != &server && other.sojuParent == server.sojuParent &&
                    other.sojuNetworkId == server.sojuNetworkId)
                    invalid("server.soju_network_id", "a unique child association per account");
        }
    }
}
bool parsePassword(const toml::table &row, string &password, string &reference) {
    exactField(row, "password_ref", reference);
    if (reference.empty())
        exactField(row, "password", password);
    return !password.empty() || (!reference.empty() && row.contains("password"));
}
void migratePassword(toml::table &row, string &password, string &reference,
                     PasswordWrites &passwords, const string &scope, const char *label) {
    const auto &next = passwords.stage(password, reference, scope, label);
    if (!next.empty())
        row.insert_or_assign("password_ref", next);
    row.erase("password");
}
void parseProfiles(const toml::table &document, Model &model, bool &migrate) {
    schemaVersion(document);
    auto readRows = [&](const char *key, auto &&visitor) {
        if (const auto *node = document.get(key)) {
            const auto *rows = node->as_array();
            if (!rows)
                invalid(key, "an array of tables");
            for (const auto &row : *rows) {
                const auto *entry = row.as_table();
                if (!entry)
                    invalid(key, "an array of tables");
                visitor(*entry);
            }
        }
    };
    readRows("identity", [&](const toml::table &row) {
        Identity identity;
        field(row, "name", identity.name);
        field(row, "nick", identity.nick);
        field(row, "username", identity.username);
        field(row, "realname", identity.realname);
        migrate |= parsePassword(row, identity.password, identity.passwordRef);
        field(row, "certificate", identity.certificate);
        field(row, "key", identity.key);
        if (const auto *nicks = row.get("backup_nicks"))
            identity.backupNicks = stringArray(*nicks, "identity.backup_nicks");
        model.identities.push_back(std::move(identity));
    });
    if (model.identities.empty())
        model.identities.emplace_back();
    readRows("server", [&](const toml::table &row) {
        ServerConfig server;
        field(row, "name", server.name);
        field(row, "alias", server.alias);
        field(row, "avatar", server.avatar);
        field(row, "address", server.host);
        field(row, "port", server.port);
        field(row, "tls", server.tls);
        field(row, "identity", server.identity);
        field(row, "sasl", server.sasl);
        migrate |= parsePassword(row, server.password, server.passwordRef);
        field(row, "bouncer", server.bouncer);
        exactField(row, "soju_account", server.sojuAccount);
        exactField(row, "soju_parent", server.sojuParent);
        exactField(row, "soju_network_id", server.sojuNetworkId);
        exactField(row, "soju_enabled", server.sojuEnabled);
        exactField(row, "soju_trusted_file_host", server.sojuTrustedFileHost);
        if (const auto *rowProxy = table(row, "proxy")) {
            for (const auto &[key, value] : *rowProxy)
                if (key != "type" && key != "host" && key != "port" && key != "username" &&
                    key != "password")
                    invalid("server.proxy", "a table with type, host, port and optional credentials");
            auto &proxy = server.proxy.emplace();
            string type;
            exactField(*rowProxy, "type", type);
            if (type == "http-connect")
                proxy.type = irc::ProxyType::HttpConnect;
            else if (type == "socks5")
                proxy.type = irc::ProxyType::Socks5;
            else
                invalid("server.proxy.type", "http-connect or socks5");
            exactField(*rowProxy, "host", proxy.host);
            exactField(*rowProxy, "port", proxy.port);
            exactField(*rowProxy, "username", proxy.username);
            exactField(*rowProxy, "password", proxy.password);
        }
        exactField(row, "profile_consent", server.profileConsent);
        if (const auto *profile = table(row, "profile"))
            for (const auto &[key, value] : *profile) {
                const auto text = value.value<string>();
                if (!text)
                    invalid("server.profile", "a table of profile strings");
                server.profile.emplace(key.str(), *text);
            }
        if (const auto *pin = table(row, "trusted_certificate")) {
            if (pin->size() != 3)
                invalid("server.trusted_certificate", "a table with host, port, and sha256");
            auto &certificate = server.trustedCertificate.emplace();
            exactField(*pin, "host", certificate.host);
            exactField(*pin, "port", certificate.port);
            exactField(*pin, "sha256", certificate.sha256);
        }
        if (const auto *channels = row.get("channels"))
            server.channels = stringArray(*channels, "server.channels");
        model.servers.push_back(std::move(server));
    });
    validateProfiles(model);
    for (auto &server : model.servers)
        if (!matchedCertificate(server))
            server.trustedCertificate.reset();
}
void parseSettings(const toml::table &document, Settings &settings, bool &migrate) {
    schemaVersion(document);
    if (const auto *row = table(document, "notifications")) {
        if (const auto *networks = table(*row, "networks"))
            for (const auto &[name, value] : *networks) {
                const auto token = value.value<string>();
                const auto level = token ? notificationLevel(*token) : std::nullopt;
                if (!level)
                    invalid("notifications.networks." + string(name.str()),
                            "DMs and highlights, All, Highlights, Silent, or Muted");
                settings.notifications.networks.emplace(string(name.str()), *level);
            }
        if (const auto *node = row->get("rules")) {
            const auto *rules = node->as_array();
            if (!rules)
                invalid("notifications.rules", "an array of highlight rules");
            for (const auto &entry : *rules) {
                const auto *rule = entry.as_table();
                if (!rule)
                    invalid("notifications.rules", "a table for each highlight rule");
                HighlightRule value;
                exactField(*rule, "phrase", value.phrase);
                exactField(*rule, "exception", value.exception);
                exactField(*rule, "network", value.network);
                exactField(*rule, "target", value.target);
                if (!value.target.empty() && value.network.empty())
                    invalid("notifications.rules.network", "a network for the conversation");
                settings.notifications.rules.push_back(std::move(value));
            }
        }
    }
    if (const auto *row = table(document, "desktop")) {
        exactField(*row, "idle_away_minutes", settings.idleAwayMinutes);
        exactField(*row, "check_releases", settings.checkReleases);
        exactField(*row, "show_tray_icon", settings.showTrayIcon);
        exactField(*row, "activity_previews", settings.activityPreviews);
    }
    if (const auto *row = table(document, "chat_summary")) {
        auto &summary = settings.chatSummary;
        exactField(*row, "command", summary.command);
        exactField(*row, "model", summary.model);
        exactField(*row, "work_directory", summary.workDirectory);
        int64_t count = summary.messageCount;
        exactField(*row, "message_count", count);
        summary.messageCount = static_cast<int>(std::clamp<int64_t>(
            count, ChatSummarySettings::minMessages, ChatSummarySettings::maxMessages));
    }
    if (const auto *row = table(document, "uploads")) {
        auto &uploads = settings.uploads;
        string provider(uploadProviderToken(uploads.provider));
        exactField(*row, "provider", provider);
        const auto parsed = parseUploadProvider(provider);
        if (!parsed)
            invalid("uploads.provider", "a supported lowercase upload provider");
        uploads.provider = *parsed;
        exactField(*row, "custom_endpoint", uploads.customEndpoint);
        exactField(*row, "expiry_hours", uploads.expiryHours);
        exactField(*row, "litterbox_expiry", uploads.litterboxExpiry);
        exactField(*row, "secret", uploads.secret);
        exactField(*row, "username", uploads.username);
        migrate |= parsePassword(*row, uploads.password, uploads.passwordRef);
        int64_t limit = static_cast<int64_t>(uploads.maxBytes / (1024 * 1024));
        exactField(*row, "size_limit_mib", limit);
        if (limit < 1 || limit > 1024 * 1024)
            invalid("uploads.size_limit_mib", "an integer from 1 through 1048576");
        uploads.maxBytes = static_cast<uint64_t>(limit) * 1024 * 1024;
    }
    // Existing preference files retain the legacy implicit level until explicitly changed.
    settings.fx = FxLevel::Full;
    if (const auto *row = table(document, "appearance")) {
        string fx = fxName(settings.fx);
        field(*row, "fx", fx);
        if (fx == "off")
            settings.fx = FxLevel::Off;
        else if (fx == "subtle")
            settings.fx = FxLevel::Subtle;
        else if (fx == "full")
            settings.fx = FxLevel::Full;
        else
            invalid("appearance.fx", "off, subtle, or full");
        string movement = sendMotionName(settings.sendMotion);
        exactField(*row, "send_motion", movement);
        settings.sendMotion = motionValue(movement, "appearance.send_motion");
        string reveal = sendRevealName(settings.sendReveal);
        exactField(*row, "send_reveal", reveal);
        settings.sendReveal = revealValue(reveal, "appearance.send_reveal");
        movement = sendMotionName(settings.incomingMotion);
        exactField(*row, "incoming_motion", movement);
        settings.incomingMotion = motionValue(movement, "appearance.incoming_motion", true);
        reveal = sendRevealName(settings.incomingReveal);
        exactField(*row, "incoming_reveal", reveal);
        settings.incomingReveal = revealValue(reveal, "appearance.incoming_reveal");
        field(*row, "incoming_duration_ms", settings.incomingDurationMs);
        string fools = foolDisplayName(settings.foolDisplay);
        exactField(*row, "fool_display", fools);
        settings.foolDisplay = foolDisplayValue(fools, "appearance.fool_display");
        exactField(*row, "fool_unread", settings.foolUnread);
        exactField(*row, "message_wrap_columns", settings.messageWrapColumns);
        field(*row, "opacity", settings.opacity);
        field(*row, "transparency", settings.transparency);
        field(*row, "background_blur", settings.backgroundBlur);
        field(*row, "scale", settings.scale);
        field(*row, "message_scale", settings.messageScale);
        field(*row, "ui_font", settings.uiFont);
        field(*row, "message_font", settings.messageFont);
        exactField(*row, "ui_font_weight", settings.uiFontWeight);
        exactField(*row, "message_font_weight", settings.messageFontWeight);
        field(*row, "timestamps", settings.timestamps);
        exactField(*row, "message_spacing", settings.chatAppearance.spacing);
        exactField(*row, "clock_12_hour", settings.chatAppearance.twelveHour);
        exactField(*row, "clock_seconds", settings.chatAppearance.seconds);
        exactField(*row, "date_divider_format", settings.chatAppearance.dateFormat);
        field(*row, "avatars", settings.avatars);
        field(*row, "avatar_style", settings.avatarStyle);
        field(*row, "theme_source", settings.themeSource);
        // The theme picker and renderer also recognize this built-in palette alias.
        if (settings.themeSource == "built-in")
            settings.themeSource = "builtin";
        field(*row, "nick_palette", settings.nickPalette);
        field(*row, "reduced_motion", settings.reducedMotion);
    }
    if (const auto *row = table(document, "previews")) {
        previewModeField(*row, "links", settings.linkPreviews);
        previewModeField(*row, "images", settings.imagePreviews);
        previewModeField(*row, "media", settings.mediaPreviews);
        exactField(*row, "max_height", settings.previewMaxHeight);
        exactField(*row, "media_max_mib", settings.previewMediaMaxMiB);
        exactField(*row, "media_max_seconds", settings.previewMediaMaxSeconds);
        exactField(*row, "allow_local", settings.previewAllowLocal);
    }
    if (const auto *row = table(document, "presentation")) {
        if (const auto *layout = row->get("message_layout")) {
            const auto legacy = messageLayoutValue(*layout, "presentation.message_layout");
            // Older versions wrote bubbles even when no layout had been chosen.
            if (legacy != MessageLayout::Bubbles)
                settings.channelMessageLayout = settings.directMessageLayout = legacy;
        }
        if (const auto *layout = row->get("channel_message_layout"))
            settings.channelMessageLayout =
                messageLayoutValue(*layout, "presentation.channel_message_layout");
        if (const auto *layout = row->get("direct_message_layout"))
            settings.directMessageLayout =
                messageLayoutValue(*layout, "presentation.direct_message_layout");
        if (row->contains("message_layouts")) {
            const auto *layouts = table(*row, "message_layouts");
            for (const auto &[name, value] : *layouts)
                settings.messageLayouts[string(name.str())] =
                    messageLayoutValue(value, "presentation.message_layouts.", name.str());
        } else if (const auto *channels = row->get("irc_channels")) {
            for (const auto &id : stringArray(*channels, "presentation.irc_channels"))
                settings.messageLayouts[id] = MessageLayout::Irc;
        }
        if (const auto *pins = row->get("pinned_buffers")) {
            for (const auto &id : stringArray(*pins, "presentation.pinned_buffers"))
                if (std::find(settings.pinnedBuffers.begin(), settings.pinnedBuffers.end(), id) ==
                    settings.pinnedBuffers.end())
                    settings.pinnedBuffers.push_back(id);
        }
        if (const auto *node = row->get("recent_insert_text")) {
            const auto *ids = node->as_array();
            if (!ids)
                invalid("presentation.recent_insert_text", "an array of stable insert text IDs");
            auto &recent = settings.recentInsertText;
            for (const auto &entry : *ids) {
                if (const auto *id = entry.as_string(); id && validInsertTextId(id->get()) &&
                    std::ranges::find(recent, id->get()) == recent.end()) {
                    recent.push_back(id->get());
                    if (recent.size() == recentInsertTextLimit)
                        break;
                }
            }
        }
    }
    if (const auto *row = table(document, "sidebar")) {
        auto &sidebar = settings.sidebar;
        exactField(*row, "manual_order", sidebar.manualOrder);
        const auto readIDs = [&](const char *key, auto add) {
            if (const auto *values = row->get(key)) {
                set<string> seen;
                for (auto &id : stringArray(*values, string("sidebar.") + key))
                    if (!id.empty() && seen.insert(id).second)
                        add(std::move(id));
            }
        };
        readIDs("hide_muted", [&](string id) { sidebar.hideMuted.insert(std::move(id)); });
        readIDs("networks", [&](string id) { sidebar.networks.push_back(std::move(id)); });
        readIDs("conversations",
                [&](string id) { sidebar.conversations.push_back(std::move(id)); });
        if (const auto *node = row->get("categories")) {
            const auto *categories = node->as_array();
            if (!categories)
                invalid("sidebar.categories", "an array of tables");
            set<string> ids;
            for (const auto &value : *categories) {
                const auto *category = value.as_table();
                if (!category)
                    invalid("sidebar.categories", "an array of tables");
                SidebarCategory entry;
                exactField(*category, "id", entry.id);
                exactField(*category, "name", entry.name);
                exactField(*category, "collapsed", entry.collapsed);
                if (entry.id.empty() || entry.name.empty() || !ids.insert(entry.id).second)
                    invalid("sidebar.categories", "unique non-empty IDs and non-empty names");
                sidebar.categories.push_back(std::move(entry));
            }
            stringMap(*row, "membership", sidebar.membership);
            std::erase_if(sidebar.membership,
                          [&](const auto &entry) { return !ids.contains(entry.second); });
        }
    }
    if (const auto *row = table(document, "composer")) {
        exactField(*row, "spellcheck", settings.spellcheck);
        exactField(*row, "spellcheck_language", settings.spellcheckLanguage);
        if (const auto *paths = row->get("spellcheck_dictionary_paths"))
            settings.spellcheckDictionaryPaths =
                stringArray(*paths, "composer.spellcheck_dictionary_paths");
        exactField(*row, "word_prediction", settings.wordPrediction);
        string formatting = "off";
        exactField(*row, "typed_formatting", formatting);
        const auto mode = std::find(typedFormattingNames.begin(), typedFormattingNames.end(),
                                    formatting);
        if (mode == typedFormattingNames.end())
            invalid("composer.typed_formatting", "off, markdown, or all");
        settings.typedFormatting =
            static_cast<TypedFormatting>(mode - typedFormattingNames.begin());
    }
    if (const auto *row = table(document, "cursor")) {
        exactField(*row, "shape", settings.cursorShape);
        exactField(*row, "blink", settings.cursorBlink);
        exactField(*row, "smooth_blink_ms", settings.cursorSmoothBlinkMs);
        exactField(*row, "trail_style", settings.cursorTrailStyle);
        if (row->contains("trail")) {
            exactField(*row, "trail", settings.cursorTrail);
        } else if (const auto *legacy = row->get("effect")) {
            const auto effect = legacy->value<std::string_view>();
            if (!effect || (*effect != "off" && *effect != "trail" && *effect != "comet" &&
                            *effect != "ribbon" && *effect != "pulse"))
                invalid("cursor.effect", "off, trail, comet, ribbon, or pulse");
            settings.cursorTrail = *effect != "off";
        }
    }
    if (const auto *row = table(document, "audio")) {
        field(*row, "enabled", settings.sound);
        field(*row, "master_volume", settings.masterVolume);
        field(*row, "pitch_variation", settings.pitchVariation);
        exactField(*row, "typing_sounds", settings.typingSounds);
        exactField(*row, "typing_pitch", settings.typingPitch);
        if (const auto *cues = table(*row, "cues")) {
            for (const auto &[name, value] : *cues) {
                if (name.str() == "echo")
                    continue;
                const auto *cue = value.as_table();
                if (!cue)
                    invalid("audio.cues." + string(name.str()), "a table");
                Cue config;
                field(*cue, "enabled", config.enabled);
                field(*cue, "volume", config.volume);
                field(*cue, "pitch", config.pitch);
                if (const auto *sound = cue->get("sound")) {
                    if (!hasCueSoundChoice(name.str()))
                        invalid("audio.cues." + string(name.str()) + ".sound",
                                "a sound choice only for a named audio event");
                    const auto choice = sound->value_exact<std::string_view>();
                    const auto option = std::ranges::find_if(cueSoundOptions, [&](const auto &entry) {
                        return choice && *choice == entry.first;
                    });
                    if (option == std::end(cueSoundOptions))
                        invalid("audio.cues." + string(name.str()) + ".sound",
                                "a supported sound ID string");
                    config.sound = static_cast<CueSound>(option - std::begin(cueSoundOptions));
                    if (config.sound == CueSound::Clear && !hasClearCueSound(name.str()))
                        invalid("audio.cues." + string(name.str()) + ".sound",
                                "a bundled sound choice for this event");
                }
                settings.cues[string(name.str())] = config;
            }
        }
    }
    if (const auto *row = table(document, "presence")) {
        string mode = presenceName(settings.presence);
        field(*row, "mode", mode);
        settings.presence = presenceMode(mode, "presence.mode");
        if (const auto *channels = table(*row, "channels"))
            for (const auto &[name, value] : *channels) {
                const auto text = value.value<string>();
                if (!text)
                    invalid("presence.channels." + string(name.str()), "a presence mode string");
                settings.channelPresence[string(name.str())] =
                    presenceMode(*text, "presence.channels." + string(name.str()), true);
            }
    }
    if (const auto *row = table(document, "typing")) {
        field(*row, "send", settings.typingSend);
        field(*row, "receive", settings.typingReceive);
    }
    if (const auto *row = table(document, "physics")) {
        field(*row, "gravity", settings.gravity);
        field(*row, "drag", settings.drag);
        field(*row, "shake", settings.shake);
    }
    if (const auto *row = table(document, "history")) {
        field(*row, "retention_days", settings.retentionDays);
        field(*row, "max_messages", settings.maxMessages);
    }
    stringMap(document, "bindings", settings.bindings);
    for (const char *obsolete :
         {"split-below", "split-right", "close-pane", "only-pane", "other-pane", "reset-layout",
          "float-pane", "dock-pane", "new-tab", "focus-conversation", "restore-workspace",
          "close-tab", "next-tab", "style-modern", "style-glass", "style-hacker"})
        settings.bindings.erase(obsolete);
    std::erase_if(settings.bindings, [](const auto &entry) {
        return entry.first.empty() || entry.first.starts_with("aux-") ||
               entry.first.starts_with("split-buffer:") ||
               entry.first.starts_with("reorder-tab:") || entry.first.starts_with("select-tab:") ||
               entry.first.starts_with("select-tab-keyboard:") ||
               entry.first.starts_with("close-tab:");
    });
    const auto *savedBindings = table(document, "bindings");
    auto legacySwitch = settings.bindings.extract("switch-chats");
    auto &switchBinding = settings.bindings.at("switch-buffer");
    const bool migratedSwitch =
        savedBindings && !legacySwitch.empty() &&
        (switchBinding.empty() || !savedBindings->contains("switch-buffer"));
    if (migratedSwitch)
        switchBinding = std::move(legacySwitch.mapped());
    const auto hasSavedBinding = [&](std::string_view name) {
        return (migratedSwitch && name == "switch-buffer") ||
               (savedBindings && savedBindings->contains(name));
    };
    // Explicit chords take precedence over stock chords, even for unknown commands.
    // Clear shadowed defaults first so they cannot block a legacy migration.
    if (savedBindings && !savedBindings->empty()) {
        for (auto &[name, binding] : settings.bindings) {
            if (binding.empty() || hasSavedBinding(name))
                continue;
            if (std::any_of(settings.bindings.begin(), settings.bindings.end(),
                            [&](const auto &entry) {
                                return !entry.second.empty() && hasSavedBinding(entry.first) &&
                                       ui_logic::bindingConflicts(binding, entry.second);
                            }))
                binding.clear();
        }
    }
    // Each migration checks new chords against the remaining bindings before assigning them.
    ui_logic::migrateMessageBindings(settings.bindings, hasSavedBinding);
    ui_logic::migrateActivityBinding(settings.bindings, hasSavedBinding);
    stringMap(document, "nick_colors", settings.nickColors);
    if (const auto *row = table(document, "workspace")) {
        if (const auto *node = row->get("people_mode")) {
            const auto mode = node->value<string>();
            if (!mode || (*mode != "expanded" && *mode != "compact" && *mode != "hidden"))
                invalid("workspace.people_mode", "expanded, compact, or hidden");
            settings.peopleMode = mode == "expanded"  ? SidebarMode::Expanded
                                  : mode == "compact" ? SidebarMode::Compact
                                                      : SidebarMode::Hidden;
        } else {
            bool visible = false;
            if (const auto *node = row->get("people_visible"); node && !node->is_boolean())
                invalid("workspace.people_visible", "a boolean");
            field(*row, "people_visible", visible);
            settings.peopleMode = visible ? SidebarMode::Expanded : SidebarMode::Hidden;
        }
    }
    stringMap(document, "workspace", settings.workspace, "people_visible", "people_mode");
    if (const auto *list = document.get("friends")) {
        const auto names = stringArray(*list, "friends");
        settings.friends = set<string>(names.begin(), names.end());
    }
    if (const auto *node = document.get("fools")) {
        const auto legacyRules = [&](const toml::node &list, const char *key) {
            auto names = stringArray(list, key);
            std::ranges::sort(names);
            const auto duplicates = std::ranges::unique(names);
            for (auto it = names.begin(); it != duplicates.begin(); ++it)
                if (!it->empty())
                    settings.foolRules.push_back({std::move(*it)});
        };
        if (const auto *row = node->as_table()) {
            if (const auto *list = row->get("rules")) {
                const auto *rules = list->as_array();
                if (!rules)
                    invalid("fools.rules", "an array of tables");
                for (const auto &entry : *rules) {
                    const auto *rule = entry.as_table();
                    if (!rule)
                        invalid("fools.rules", "an array of tables");
                    FoolRule value;
                    string display;
                    exactField(*rule, "nick", value.nick);
                    exactField(*rule, "server", value.server);
                    exactField(*rule, "display", display);
                    if (!display.empty() && display != "default")
                        value.display = foolDisplayValue(display, "fools.rules.display");
                    settings.foolRules.push_back(std::move(value));
                }
            } else if (const auto *legacy = row->get("names")) {
                legacyRules(*legacy, "fools.names");
            }
            if (const auto *buffers = table(*row, "buffers"))
                for (const auto &[name, value] : *buffers) {
                    const auto shown = value.value<bool>();
                    if (!shown)
                        invalid("fools.buffers." + string(name.str()), "a boolean");
                    settings.bufferFools[string(name.str())] = *shown;
                }
        } else {
            legacyRules(*node, "fools");
        }
    }
    validate(settings);
}
toml::array array(const auto &values) {
    toml::array result;
    for (const auto &value : values)
        result.push_back(value);
    return result;
}
toml::table mapping(const map<string, string> &values) {
    toml::table result;
    for (const auto &[key, value] : values)
        result.insert(key, value);
    return result;
}
string formatted(const toml::table &document) {
    std::ostringstream output;
    output << document;
    return output.str() + "\n";
}
toml::table profileDocument(Model &model, PasswordWrites &passwords) {
    toml::array identities, servers;
    for (auto &identity : model.identities) {
        toml::table row{{"name", identity.name},
                        {"nick", identity.nick},
                        {"username", identity.username},
                        {"realname", identity.realname},
                        {"certificate", identity.certificate},
                        {"key", identity.key}};
        const auto &reference = passwords.stage(identity.password, identity.passwordRef,
                                                identityScope, "Identity password");
        if (!reference.empty())
            row.insert("password_ref", reference);
        if (!identity.backupNicks.empty())
            row.insert("backup_nicks", array(identity.backupNicks));
        identities.push_back(std::move(row));
    }
    for (auto &server : model.servers) {
        toml::table row{{"name", server.name},
                        {"alias", server.alias},
                        {"avatar", server.avatar},
                        {"address", server.host},
                        {"port", server.port},
                        {"tls", server.tls},
                        {"identity", server.identity},
                        {"sasl", server.sasl},
                        {"bouncer", server.bouncer},
                        {"soju_account", server.sojuAccount},
                        {"soju_parent", server.sojuParent},
                        {"soju_network_id", server.sojuNetworkId},
                        {"soju_enabled", server.sojuEnabled},
                        {"soju_trusted_file_host", server.sojuTrustedFileHost},
                        {"channels", array(server.channels)}};
        const auto &reference =
            passwords.stage(server.password, server.passwordRef, serverScope, "Server PASS");
        if (!reference.empty())
            row.insert("password_ref", reference);
        if (!server.profile.empty())
            row.insert("profile", mapping(server.profile));
        if (!server.profileConsent.empty())
            row.insert("profile_consent", server.profileConsent);
        if (const auto *pin = matchedCertificate(server))
            row.insert(
                "trusted_certificate",
                toml::table{{"host", pin->host}, {"port", pin->port}, {"sha256", pin->sha256}});
        if (const auto &proxy = server.proxy) {
            toml::table settings{
                {"type", proxy->type == irc::ProxyType::HttpConnect ? "http-connect" : "socks5"},
                {"host", proxy->host},
                {"port", proxy->port}};
            if (!proxy->username.empty()) {
                settings.insert("username", proxy->username);
                settings.insert("password", proxy->password);
            }
            row.insert("proxy", std::move(settings));
        }
        servers.push_back(std::move(row));
    }
    return toml::table{
        {"schema_version", 1}, {"identity", std::move(identities)}, {"server", std::move(servers)}};
}
toml::table settingsDocument(Settings &settings, PasswordWrites &passwords) {
    toml::table cues, channels, bufferFools, messageLayouts;
    toml::table notificationNetworks;
    for (const auto &[name, level] : settings.notifications.networks)
        notificationNetworks.insert(name, notificationName(level));
    toml::array highlightRules;
    for (const auto &rule : settings.notifications.rules)
        highlightRules.push_back(toml::table{{"phrase", rule.phrase}, {"exception", rule.exception},
                                            {"network", rule.network}, {"target", rule.target}});
    for (const auto &[name, cue] : settings.cues) {
        toml::table row{{"enabled", cue.enabled}, {"volume", cue.volume}, {"pitch", cue.pitch}};
        const auto sound = std::size_t(cue.sound);
        if (cue.sound != CueSound::Soft && sound < std::size(cueSoundOptions) &&
            hasCueSoundChoice(name) && (cue.sound != CueSound::Clear || hasClearCueSound(name)))
            row.insert("sound", cueSoundOptions[sound].first);
        cues.insert(name, std::move(row));
    }
    for (const auto &[name, mode] : settings.channelPresence)
        channels.insert(name, presenceName(mode));
    for (const auto &[name, shown] : settings.bufferFools)
        bufferFools.insert(name, shown);
    toml::array foolRules;
    for (const auto &rule : settings.foolRules)
        foolRules.push_back(toml::table{
            {"nick", rule.nick},
            {"server", rule.server},
            {"display",
             rule.display ? foolDisplayName(*rule.display, "fools.rules.display") : "default"}});
    for (const auto &[name, layout] : settings.messageLayouts)
        messageLayouts.insert(name,
                              messageLayoutName(layout, "presentation.message_layouts.", name));
    auto bindings = mapping(settings.bindings);
    for (const char *obsolete : {"style-modern", "style-glass", "style-hacker"})
        bindings.erase(obsolete);
    auto workspace = mapping(settings.workspace);
    workspace.erase("people_visible");
    workspace.insert_or_assign("people_mode", peopleModeName(settings.peopleMode));
    const auto &sidebar = settings.sidebar;
    toml::array categories;
    for (const auto &category : sidebar.categories)
        categories.push_back(toml::table{{"id", category.id}, {"name", category.name},
                                         {"collapsed", category.collapsed}});
    auto &config = settings.uploads;
    toml::table uploads{
        {"provider", string(uploadProviderToken(config.provider))},
        {"custom_endpoint", config.customEndpoint},
        {"expiry_hours", config.expiryHours},
        {"litterbox_expiry", config.litterboxExpiry},
        {"secret", config.secret},
        {"size_limit_mib", static_cast<int64_t>(config.maxBytes / (1024 * 1024))},
        {"username", config.username}};
    const auto &reference =
        config.password.empty() ? config.passwordRef :
        passwords.stage(config.password, config.passwordRef, uploadPasswordScope(config),
                        "Upload password");
    if (!reference.empty())
        uploads.insert("password_ref", reference);
    const auto &summary = settings.chatSummary;
    return toml::table{
        {"schema_version", 1},
        {"uploads", std::move(uploads)},
        {"notifications", toml::table{{"networks", std::move(notificationNetworks)},
                                      {"rules", std::move(highlightRules)}}},
        {"desktop", toml::table{{"idle_away_minutes", settings.idleAwayMinutes},
                                {"check_releases", settings.checkReleases},
                                {"show_tray_icon", settings.showTrayIcon},
                                {"activity_previews", settings.activityPreviews}}},
        {"chat_summary",
         toml::table{{"command", summary.command},
                     {"model", summary.model},
                     {"work_directory", summary.workDirectory},
                     {"message_count", std::clamp(summary.messageCount,
                                                  ChatSummarySettings::minMessages,
                                                  ChatSummarySettings::maxMessages)}}},
        {"friends", array(settings.friends)},
        {"fools",
         toml::table{{"rules", std::move(foolRules)}, {"buffers", std::move(bufferFools)}}},
        {"appearance", toml::table{{"fx", fxName(settings.fx)},
                                   {"send_motion", sendMotionName(settings.sendMotion)},
                                   {"send_reveal", sendRevealName(settings.sendReveal)},
                                   {"incoming_motion", sendMotionName(settings.incomingMotion)},
                                   {"incoming_reveal", sendRevealName(settings.incomingReveal)},
                                   {"incoming_duration_ms", settings.incomingDurationMs},
                                   {"fool_display", foolDisplayName(settings.foolDisplay)},
                                   {"fool_unread", settings.foolUnread},
                                   {"message_wrap_columns", settings.messageWrapColumns},
                                   {"opacity", settings.opacity},
                                   {"transparency", settings.transparency},
                                   {"background_blur", settings.backgroundBlur},
                                   {"scale", settings.scale},
                                   {"message_scale", settings.messageScale},
                                   {"ui_font", settings.uiFont},
                                   {"message_font", settings.messageFont},
                                   {"ui_font_weight", settings.uiFontWeight},
                                   {"message_font_weight", settings.messageFontWeight},
                                   {"timestamps", settings.timestamps},
                                   {"message_spacing", settings.chatAppearance.spacing},
                                   {"clock_12_hour", settings.chatAppearance.twelveHour},
                                   {"clock_seconds", settings.chatAppearance.seconds},
                                   {"date_divider_format", settings.chatAppearance.dateFormat},
                                   {"avatars", settings.avatars},
                                   {"avatar_style", settings.avatarStyle},
                                   {"theme_source", settings.themeSource},
                                   {"nick_palette", settings.nickPalette},
                                   {"reduced_motion", settings.reducedMotion}}},
        {"previews", toml::table{{"links", previewModeName(settings.linkPreviews)},
                                 {"images", previewModeName(settings.imagePreviews)},
                                 {"media", previewModeName(settings.mediaPreviews)},
                                 {"max_height", settings.previewMaxHeight},
                                 {"media_max_mib", settings.previewMediaMaxMiB},
                                 {"allow_local", settings.previewAllowLocal},
                                 {"media_max_seconds", settings.previewMediaMaxSeconds}}},
        {"presentation",
         toml::table{
             {"channel_message_layout", messageLayoutName(settings.channelMessageLayout,
                                                          "presentation.channel_message_layout")},
             {"direct_message_layout", messageLayoutName(settings.directMessageLayout,
                                                         "presentation.direct_message_layout")},
             {"message_layouts", std::move(messageLayouts)},
             {"pinned_buffers", array(settings.pinnedBuffers)},
             {"recent_insert_text", array(settings.recentInsertText)}}},
        {"sidebar", toml::table{{"manual_order", sidebar.manualOrder},
                                {"hide_muted", array(sidebar.hideMuted)},
                                {"networks", array(sidebar.networks)},
                                {"conversations", array(sidebar.conversations)},
                                {"categories", std::move(categories)},
                                {"membership", mapping(sidebar.membership)}}},
        {"composer",
         toml::table{{"spellcheck", settings.spellcheck},
                     {"spellcheck_language", settings.spellcheckLanguage},
                     {"spellcheck_dictionary_paths", array(settings.spellcheckDictionaryPaths)},
                     {"word_prediction", settings.wordPrediction},
                     {"typed_formatting",
                      typedFormattingNames[static_cast<std::size_t>(settings.typedFormatting)]}}},
        {"cursor", toml::table{{"shape", settings.cursorShape},
                               {"blink", settings.cursorBlink},
                               {"smooth_blink_ms", settings.cursorSmoothBlinkMs},
                               {"trail", settings.cursorTrail},
                               {"trail_style", settings.cursorTrailStyle}}},
        {"audio", toml::table{{"enabled", settings.sound},
                              {"master_volume", settings.masterVolume},
                              {"pitch_variation", settings.pitchVariation},
                              {"typing_sounds", settings.typingSounds},
                              {"typing_pitch", settings.typingPitch},
                              {"cues", std::move(cues)}}},
        {"presence",
         toml::table{{"mode", presenceName(settings.presence)}, {"channels", std::move(channels)}}},
        {"typing", toml::table{{"send", settings.typingSend}, {"receive", settings.typingReceive}}},
        {"physics", toml::table{{"gravity", settings.gravity},
                                {"drag", settings.drag},
                                {"shake", settings.shake}}},
        {"history", toml::table{{"retention_days", settings.retentionDays},
                                {"max_messages", settings.maxMessages}}},
        {"bindings", std::move(bindings)},
        {"nick_colors", mapping(settings.nickColors)},
        {"workspace", std::move(workspace)}};
}
void serverNanoseconds(sqlite3_context *context, int, sqlite3_value **values) {
    const auto *text = sqlite3_value_text(values[0]);
    const auto timestamp =
        text ? irc::parseTimestampParts({reinterpret_cast<const char *>(text),
                                         static_cast<size_t>(sqlite3_value_bytes(values[0]))})
             : std::nullopt;
    sqlite3_result_int(context, timestamp ? timestamp->nanoseconds : 0);
}
} // namespace

Settings defaultSettings() {
    Settings settings;
    for (const char *cue :
         {"kick",   "ban",  "netsplit", "mention",    "reaction", "redact",  "join",
          "part",   "quit", "unread",   "disconnect", "send",     "message", "action",
          "notice", "boom", "rumble",   "ding",       "blip",     "tick",    "whoosh",
          "click",  "pop",  "hush",     "power_down"})
        settings.cues.emplace(cue, Cue{});
    settings.bindings = defaultBindings();
    return settings;
}

bool actualNickMention(std::string_view text, std::string_view nick, std::string_view caseMapping) {
    if (nick.empty())
        return false;
    const string foldedText = irc::casefold(text, caseMapping);
    const string foldedNick = irc::casefold(nick, caseMapping);
    const auto boundary = [](char c) {
        return !std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '[' &&
               c != ']' && c != '{' && c != '}' && c != '|' && c != '\\' && c != '`';
    };
    for (size_t at = 0; (at = foldedText.find(foldedNick, at)) != string::npos;
         at += foldedNick.size())
        if ((at == 0 || boundary(foldedText[at - 1])) &&
            (at + foldedNick.size() == foldedText.size() ||
             boundary(foldedText[at + foldedNick.size()])))
            return true;
    return false;
}

string validateIdentityProfile(const Model &model, std::size_t index) {
    if (index >= model.identities.size())
        return "Choose an identity.";
    const auto &identity = model.identities[index];
    if (const auto error = identityFieldsError(identity); !error.empty())
        return string(error);
    for (std::size_t i = 0; i < model.identities.size(); ++i)
        if (i != index && model.identities[i].name == identity.name)
            return "Identity profile names must be unique.";
    return {};
}

string validateServerProfile(const Model &model, std::size_t index) {
    if (index >= model.servers.size())
        return "Choose a network.";
    const auto &server = model.servers[index];
    const ServerConfig *endpoint = &server;
    if (!server.sojuParent.empty()) {
        const auto parent =
            std::find_if(model.servers.begin(), model.servers.end(), [&](const auto &entry) {
                return entry.name == server.sojuParent && entry.sojuAccount;
            });
        if (parent == model.servers.end())
            return "Choose an existing soju account parent.";
        endpoint = &*parent;
        for (std::size_t i = 0; i < model.servers.size(); ++i)
            if (i != index && model.servers[i].sojuParent == server.sojuParent &&
                model.servers[i].sojuNetworkId == server.sojuNetworkId)
                return "This remote network is already associated with another local profile.";
    }
    const auto identity =
        std::find_if(model.identities.begin(), model.identities.end(),
                     [&](const auto &profile) { return profile.name == endpoint->identity; });
    if (identity != model.identities.end())
        if (auto error =
                validateIdentityProfile(model, std::size_t(identity - model.identities.begin()));
            !error.empty())
            return error;
    if (const auto error =
            serverFieldsError(server, identity == model.identities.end() ? nullptr : &*identity);
        !error.empty())
        return string(error);
    for (std::size_t i = 0; i < model.servers.size(); ++i)
        if (i != index && model.servers[i].name == server.name)
            return "Network names must be unique.";
    return {};
}

struct Storage::Impl {
    fs::path config = xdgDirectory("XDG_CONFIG_HOME", ".config");
    fs::path data = xdgDirectory("XDG_DATA_HOME", ".local/share");
    WriterLock configWriter, dataWriter;
    sqlite3 *db = nullptr;
    std::stop_token credentialStop;
    int retentionDays = 30, maxMessages = 100000;
    unsigned historyWriteDepth = 0;
    vector<string> historyInvalidations;
    bool configSafe = true;
    // Both canonical files share the same directory-sync state.
    bool configDirectorySyncPending = true;
    struct MentionScan {
        string nick, mapping;
        int64_t sequence = 0;
    };
    map<string, MentionScan> mentionScans;
    void requireSafeConfig() const {
        if (!configSafe)
            fail("save refused after a configuration load failure; fix the configuration and "
                 "reload before saving (existing files were preserved)");
    }
    explicit Impl(bool exclusiveWriter, std::stop_token stop) : credentialStop(std::move(stop)) {
        privateDirectory(config);
        privateDirectory(data);
        if (exclusiveWriter) {
            configWriter.lock(config / "config.writer");
            dataWriter.lock(data / "history.writer");
        }
        const fs::path database = data / "state.sqlite3";
        const int fd = ::open(database.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0)
            systemFail("open database", database);
        if (::fchmod(fd, 0600) != 0) {
            const int error = errno;
            ::close(fd);
            errno = error;
            systemFail("secure database", database);
        }
        closeChecked(fd, database);
        const int result = sqlite3_open_v2(
            database.c_str(), &db,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
        if (result != SQLITE_OK) {
            const string detail = db ? sqlite3_errmsg(db) : "out of memory";
            if (db)
                sqlite3_close(db);
            db = nullptr;
            fail("open " + database.string() + ": " + detail);
        }
        try {
            databaseCheck(db, sqlite3_busy_timeout(db, 5000), "set database busy timeout");
            databaseCheck(
                db,
                sqlite3_create_function_v2(db, "server_nanoseconds", 1,
                                           SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS,
                                           nullptr, serverNanoseconds, nullptr, nullptr, nullptr),
                "register server timestamp ordering");
            execute(db, "PRAGMA foreign_keys=ON; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; "
                        "PRAGMA secure_delete=ON;");
            Transaction migration(db);
            int64_t version = 0;
            {
                Statement query(db, "PRAGMA user_version");
                if (query.step())
                    version = query.integer(0);
            }
            if (version > 15)
                fail("database schema " + std::to_string(version) +
                     " is newer than this BlastIRC supports; schema was not modified");
            if (version < 1)
                execute(db,
                        "CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);"
                        "CREATE TABLE buffers(id TEXT PRIMARY KEY,server TEXT NOT NULL DEFAULT "
                        "'',target TEXT NOT NULL DEFAULT '',title TEXT NOT NULL DEFAULT '',kind "
                        "TEXT NOT NULL DEFAULT 'channel',draft TEXT NOT NULL DEFAULT '',topic TEXT "
                        "NOT NULL DEFAULT '',read_marker TEXT NOT NULL DEFAULT '',unread INTEGER "
                        "NOT NULL DEFAULT 0);"
                        "CREATE TABLE messages(seq INTEGER PRIMARY KEY AUTOINCREMENT,buffer TEXT "
                        "NOT NULL,id TEXT,nick TEXT NOT NULL,text TEXT NOT NULL,time TEXT NOT "
                        "NULL,reply TEXT NOT NULL,label TEXT NOT NULL,timestamp INTEGER NOT "
                        "NULL,received_at INTEGER NOT NULL,sort_time INTEGER NOT NULL,own INTEGER "
                        "NOT NULL,pending INTEGER NOT NULL,deleted INTEGER NOT NULL,mention "
                        "INTEGER NOT NULL,action INTEGER NOT NULL,presence INTEGER NOT "
                        "NULL,local_echo INTEGER NOT NULL DEFAULT 0,UNIQUE(buffer,id));"
                        "CREATE INDEX messages_buffer_order ON messages(buffer,sort_time,seq);"
                        "CREATE INDEX messages_order ON messages(sort_time,seq);"
                        "CREATE INDEX messages_label ON messages(buffer,label);"
                        "PRAGMA user_version=1;");
            if (version < 2)
                execute(db, "CREATE TABLE reactions(message INTEGER NOT NULL REFERENCES "
                            "messages(seq) ON DELETE CASCADE,emoji TEXT NOT NULL,nick TEXT NOT "
                            "NULL,ordinal INTEGER NOT NULL,PRIMARY KEY(message,emoji,nick));"
                            "PRAGMA user_version=2;");
            if (version < 3)
                execute(db, "CREATE TABLE closed_buffers(id TEXT PRIMARY KEY NOT NULL);"
                            "PRAGMA user_version=3;");
            if (version < 4)
                execute(db, "CREATE TABLE queued_sends(seq INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "buffer TEXT NOT NULL,label TEXT NOT NULL,text TEXT NOT NULL,"
                            "UNIQUE(buffer,label));"
                            "PRAGMA user_version=4;");
            if (version < 5)
                execute(db, "DROP INDEX messages_buffer_order;"
                            "DROP INDEX messages_order;"
                            "CREATE INDEX messages_buffer_order ON "
                            "messages(buffer,sort_time,server_nanoseconds(time),seq);"
                            "CREATE INDEX messages_order ON "
                            "messages(sort_time,server_nanoseconds(time),seq);"
                            "CREATE INDEX IF NOT EXISTS messages_provisional ON messages(buffer) "
                            "WHERE own=1 AND local_echo=1;"
                            "PRAGMA user_version=5;");
            if (version < 6)
                execute(db, "CREATE INDEX IF NOT EXISTS messages_time ON "
                            "messages(buffer,time,sort_time,server_nanoseconds(time),seq);"
                            "PRAGMA user_version=6;");
            if (version < 7)
                execute(db, "ALTER TABLE messages ADD activity INTEGER NOT NULL DEFAULT 0;"
                            "PRAGMA user_version=7;");
            if (version < 8)
                execute(db, "ALTER TABLE messages ADD activity_target TEXT NOT NULL DEFAULT '';"
                            "PRAGMA user_version=8;");
            if (version < 9)
                execute(db, "ALTER TABLE buffers ADD muted INTEGER NOT NULL DEFAULT 0;"
                            "ALTER TABLE buffers ADD archived INTEGER NOT NULL DEFAULT 0;"
                            "PRAGMA user_version=9;");
            if (version < 10)
                execute(
                    db,
                    "CREATE TABLE history_state(buffer TEXT PRIMARY KEY,oldest_id TEXT NOT NULL,"
                    "oldest_time TEXT NOT NULL,newest_id TEXT NOT NULL,newest_time TEXT NOT NULL,"
                    "beginning INTEGER NOT NULL);"
                    "CREATE TABLE history_gaps(id INTEGER PRIMARY KEY AUTOINCREMENT,"
                    "buffer TEXT NOT NULL,older_id TEXT NOT NULL,older_time TEXT NOT NULL,"
                    "newer_id TEXT NOT NULL,newer_time TEXT NOT NULL,unavailable INTEGER NOT NULL);"
                    "CREATE INDEX history_gaps_buffer ON history_gaps(buffer);"
                    "CREATE TABLE history_discovery(server TEXT PRIMARY KEY,watermark TEXT NOT "
                    "NULL,"
                    "backfill_upper TEXT NOT NULL,backfill_complete INTEGER NOT NULL);"
                    "ALTER TABLE closed_buffers ADD discarded_at TEXT NOT NULL DEFAULT '';"
                    "PRAGMA user_version=10;");
            if (version < 11)
                execute(db,
                        "ALTER TABLE messages ADD tie_order INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(tie_order>=0);"
                        "ALTER TABLE messages ADD tie_order_confirmed INTEGER NOT NULL DEFAULT 0 "
                        "CHECK(tie_order_confirmed IN (0,1));"
                        "UPDATE messages SET tie_order=seq;"
                        "DROP INDEX messages_buffer_order; DROP INDEX messages_order;"
                        "DROP INDEX messages_time;"
                        "CREATE INDEX messages_buffer_order ON messages(buffer,sort_time,"
                        "server_nanoseconds(time),tie_order,seq);"
                        "CREATE INDEX messages_order ON messages(sort_time,"
                        "server_nanoseconds(time),tie_order,seq);"
                        "CREATE INDEX messages_time ON messages(buffer,time,sort_time,"
                        "server_nanoseconds(time),tie_order,seq);"
                        "CREATE INDEX messages_chat_activity ON messages(buffer,sort_time,"
                        "server_nanoseconds(time),seq) WHERE presence=0 AND deleted=0;"
                        "PRAGMA user_version=11;");
            if (version < 12)
                execute(db, "ALTER TABLE messages ADD mention_nick TEXT NOT NULL DEFAULT '';"
                            "PRAGMA user_version=12;");
            if (version < 13)
                execute(db,
                        "CREATE TABLE IF NOT EXISTS bookmarks(message INTEGER PRIMARY KEY "
                        "REFERENCES messages(seq) ON DELETE CASCADE,saved_at INTEGER NOT NULL);"
                        "CREATE TABLE IF NOT EXISTS reaction_events(seq INTEGER PRIMARY KEY "
                        "AUTOINCREMENT,message INTEGER NOT NULL REFERENCES messages(seq) "
                        "ON DELETE CASCADE,event_key TEXT,UNIQUE(message,event_key));"
                        "CREATE TABLE IF NOT EXISTS reaction_activity(message INTEGER NOT NULL "
                        "REFERENCES messages(seq) ON DELETE CASCADE,emoji TEXT NOT NULL,"
                        "actor_key TEXT NOT NULL,actor TEXT NOT NULL,active INTEGER NOT NULL,"
                        "event_at INTEGER NOT NULL,event_time TEXT NOT NULL,event_seq INTEGER NOT NULL,"
                        "added_at INTEGER NOT NULL,added_time TEXT NOT NULL,added_seq INTEGER NOT NULL,"
                        "PRIMARY KEY(message,emoji,actor_key));"
                        "CREATE INDEX IF NOT EXISTS reaction_activity_order ON reaction_activity("
                        "added_at DESC,server_nanoseconds(added_time) DESC,added_seq DESC) "
                        "WHERE active=1;"
                        "CREATE TABLE IF NOT EXISTS nick_notes(server TEXT NOT NULL,"
                        "nick TEXT NOT NULL,note TEXT NOT NULL,PRIMARY KEY(server,nick));"
                        "CREATE TRIGGER IF NOT EXISTS redact_collections AFTER UPDATE OF deleted "
                        "ON messages WHEN NEW.deleted=1 AND OLD.deleted=0 BEGIN "
                        "DELETE FROM bookmarks WHERE message=NEW.seq;"
                        "DELETE FROM reaction_events WHERE message=NEW.seq;"
                        "DELETE FROM reaction_activity WHERE message=NEW.seq; END;"
                        "PRAGMA user_version=13;");
            if (version < 10) {
                // Keep legacy cache intact, but establish its pre-network tail before a
                // new live event can become the fallback boundary of an offline gap.
                Statement buffers(db, "SELECT id FROM buffers WHERE server<>'' AND target<>'' "
                                      "AND kind IN ('channel','query') AND target<>'*server*' "
                                      "AND NOT EXISTS(SELECT 1 FROM closed_buffers "
                                      "WHERE closed_buffers.id=buffers.id)");
                while (buffers.step()) {
                    const string id = buffers.text(0);
                    auto cursor = latestStoredHistoryBoundary(db, id);
                    if (!cursor)
                        continue;
                    if (!irc::parseTimestampParts(cursor->time))
                        cursor->time.clear();
                    Statement seed(db, "INSERT INTO history_state "
                                       "VALUES(?,'','',?,?,0)");
                    seed.bind(1, id);
                    seed.bind(2, cursor->id);
                    seed.bind(3, cursor->time);
                    seed.step();
                }
            }
            if (version < 14)
                execute(db, "ALTER TABLE messages ADD COLUMN preview_origin INTEGER NOT NULL "
                            "DEFAULT 0 CHECK(preview_origin IN (0,1,2));"
                            "PRAGMA user_version=14;");
            if (version < 15)
                execute(db, "CREATE TABLE chat_summaries(seq INTEGER PRIMARY KEY AUTOINCREMENT,"
                            "source_buffer TEXT NOT NULL,source_target TEXT NOT NULL,"
                            "timestamp INTEGER NOT NULL,markdown TEXT NOT NULL);"
                            "PRAGMA user_version=15;");
            migration.commit();
        } catch (...) {
            sqlite3_close(db);
            db = nullptr;
            throw;
        }
    }
    ~Impl() {
        if (db)
            sqlite3_close(db);
    }
    void invalidateHistory(const string &buffer) {
        Statement state(db, "DELETE FROM history_state WHERE buffer=?");
        state.bind(1, buffer);
        state.step();
        const bool hadState = sqlite3_changes(db) != 0;
        Statement gaps(db, "DELETE FROM history_gaps WHERE buffer=?");
        gaps.bind(1, buffer);
        gaps.step();
        if (hadState || sqlite3_changes(db) != 0)
            historyInvalidations.push_back(buffer);
    }
    void trim(bool completedPage = false) {
        if (historyWriteDepth && !completedPage)
            return;
        // Expiry destroys continuity proof, not merely the visible in-memory tail.
        if (retentionDays > 0) {
            Statement affected(db, "SELECT DISTINCT buffer FROM messages WHERE sort_time<?");
            affected.bind(1, nowSeconds() - static_cast<int64_t>(retentionDays) * 86400);
            while (affected.step())
                invalidateHistory(affected.text(0));
            Statement expired(db, "DELETE FROM messages WHERE sort_time < ?");
            expired.bind(1, nowSeconds() - static_cast<int64_t>(retentionDays) * 86400);
            expired.step();
        }
        int64_t count = 0;
        {
            Statement query(db, "SELECT COUNT(*) FROM messages");
            if (query.step())
                count = query.integer(0);
        }
        if (count > maxMessages) {
            Statement affected(
                db, "SELECT DISTINCT buffer FROM (SELECT buffer FROM messages "
                    "ORDER BY sort_time,server_nanoseconds(time),tie_order,seq LIMIT ?)");
            affected.bind(1, count - maxMessages);
            while (affected.step())
                invalidateHistory(affected.text(0));
            Statement excess(db,
                             "DELETE FROM messages WHERE seq IN (SELECT seq FROM messages "
                             "ORDER BY sort_time,server_nanoseconds(time),tie_order,seq LIMIT ?)");
            excess.bind(1, count - maxMessages);
            excess.step();
        }
    }
    void writeBuffer(const Buffer &buffer) {
        if (buffer.kind == "mentions" || buffer.kind == "search")
            return;
        Statement write(
            db,
            "INSERT INTO "
            "buffers(id,server,target,title,kind,draft,topic,read_marker,unread,muted,archived) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
            "server=excluded.server,target=excluded.target,title=excluded.title,kind=excluded.kind,"
            "draft=excluded.draft,topic=excluded.topic,read_marker=excluded.read_marker,unread="
            "excluded.unread,muted=excluded.muted,archived=excluded.archived");
        write.bind(1, buffer.id);
        write.bind(2, buffer.server);
        write.bind(3, buffer.target);
        write.bind(4, buffer.title);
        write.bind(5, buffer.kind);
        write.bind(6, buffer.draft);
        write.bind(7, buffer.topic);
        write.bind(8, buffer.readMarker);
        write.bind(9, static_cast<int64_t>(std::max(0, buffer.unread)));
        // The former boolean mute column encodes Inherit (0) and Muted (1) unchanged.
        write.bind(10, static_cast<int64_t>(buffer.conversationNotificationLevel()));
        write.bind(11, static_cast<int64_t>(buffer.archived));
        write.step();
    }
    void retireSend(const string &buffer, const string &label) {
        Statement remove(db, "DELETE FROM queued_sends WHERE buffer=? AND label=?");
        remove.bind(1, buffer);
        remove.bind(2, label);
        remove.step();
    }
    bool sendCovered(const string &buffer, const string &label, size_t parts) {
        if (!parts || parts > static_cast<size_t>(maxMessages))
            return false;
        Statement query(db, "SELECT DISTINCT label FROM messages WHERE buffer=? AND own=1 AND "
                            "deleted=0 AND (label=? OR substr(label,1,length(?))=?)");
        query.bind(1, buffer);
        query.bind(2, label);
        const string prefix = label + ".part";
        query.bind(3, prefix);
        query.bind(4, prefix);
        size_t stored = 0;
        while (query.step()) {
            const string part = query.text(0);
            if (part == label) {
                ++stored;
                continue;
            }
            const char *start = part.data() + prefix.size(), *end = part.data() + part.size();
            size_t index = 0;
            const auto parsed = std::from_chars(start, end, index);
            if (start != end && *start != '0' && parsed.ec == std::errc{} && parsed.ptr == end &&
                index > 0 && index < parts)
                ++stored;
        }
        return stored == parts;
    }
    void removeSendGhosts(const string &buffer, const string &label) {
        Statement remove(db, "DELETE FROM messages WHERE buffer=?1 AND own=1 AND local_echo=1 "
                             "AND (label=?2 OR (substr(label,1,length(?3))=?3 AND "
                             "substr(label,length(?3)+1)<>'' AND "
                             "substr(label,length(?3)+1) NOT GLOB '*[^0-9]*'))");
        remove.bind(1, buffer);
        remove.bind(2, label);
        remove.bind(3, label + ".part");
        remove.step();
    }
    void closeBuffer(const string &buffer, const vector<string> &submissions = {}) {
        Statement close(db, "INSERT INTO closed_buffers(id,discarded_at) "
                            "VALUES(?,strftime('%Y-%m-%dT%H:%M:%fZ','now')) "
                            "ON CONFLICT(id) DO UPDATE SET discarded_at=excluded.discarded_at");
        close.bind(1, buffer);
        close.step();
        // Retain authoritative source context, never a closed composer's private draft.
        Statement remove(db, "UPDATE buffers SET draft='',read_marker='',unread=0 WHERE id=?");
        remove.bind(1, buffer);
        remove.step();
        for (const auto &label : submissions)
            removeSendGhosts(buffer, label);
        // Backups may already be retired while these local echoes remain unconfirmed.
        Statement ghosts(db, "DELETE FROM messages WHERE buffer=? AND own=1 AND local_echo=1");
        ghosts.bind(1, buffer);
        ghosts.step();
        Statement discard(db, "DELETE FROM queued_sends WHERE buffer=?");
        discard.bind(1, buffer);
        discard.step();
    }
    bool persist(const string &buffer, const Message &message, const string &completedSend,
                 size_t completedParts, bool confirmed, const Buffer *source,
                 int64_t *storedSequence, int64_t *storedOrder, int64_t *storedSortTime) {
        if (buffer.empty())
            fail("cannot store a message without a buffer ID");
        if (source && source->id != buffer)
            fail("message source context does not match its buffer ID");
        Transaction transaction(db);
        if (source && (source->kind == "channel" || source->kind == "query")) {
            Statement context(
                db, "INSERT INTO buffers(id,server,target,title,kind,archived) VALUES(?,?,?,?,?,?) "
                    "ON CONFLICT(id) DO UPDATE SET server=excluded.server,target=excluded.target,"
                    "title=excluded.title,kind=excluded.kind WHERE server<>excluded.server OR "
                    "target<>excluded.target OR title<>excluded.title OR kind<>excluded.kind");
            context.bind(1, source->id);
            context.bind(2, source->server);
            context.bind(3, source->target);
            context.bind(4, source->title);
            context.bind(5, source->kind);
            context.bind(6, int64_t(source->archived));
            context.step();
        }
        int64_t sequence = 0, received = nowSeconds();
        int64_t order = -1, orderConfirmed = 0, oldSortTime = 0, oldNanoseconds = 0;
        bool deleted = message.deleted;
        // 0: server-confirmed, 1: provisional, 2: written without an echo acknowledgement.
        int64_t localEcho =
            message.own && (message.pending || message.sendStatus == SendStatus::Unknown) ? 1 : 0;
        {
            Statement existing(
                db, "SELECT seq,deleted,received_at,local_echo,id,tie_order,sort_time,time,"
                    "tie_order_confirmed FROM messages WHERE "
                    "buffer=? AND ((id IS NOT NULL AND id=?) OR (local_echo IN (1,2) AND "
                    "label<>'' AND label=? AND ?=1)) ORDER BY (id=?) DESC LIMIT 1");
            existing.bind(1, buffer);
            existing.bind(2, message.id);
            existing.bind(3, message.label);
            existing.bind(4, static_cast<int64_t>(message.own));
            existing.bind(5, message.id);
            if (existing.step()) {
                sequence = existing.integer(0);
                deleted = deleted || existing.integer(1) != 0;
                received = existing.integer(2);
                order = existing.integer(5);
                oldSortTime = existing.integer(6);
                if (const auto time = irc::parseTimestampParts(existing.text(7)))
                    oldNanoseconds = time->nanoseconds;
                orderConfirmed = existing.integer(8);
                if (!localEcho && existing.text(4) == message.id)
                    localEcho = existing.integer(3);
            }
        }
        // IDs assigned to otherwise unidentified rows remain usable after a restart.
        if (!sequence)
            if (const auto local = localSequence(message.id)) {
                Statement existing(db, "SELECT seq,deleted,received_at,local_echo,id,tie_order,"
                                       "sort_time,time,tie_order_confirmed FROM messages "
                                       "WHERE buffer=? AND seq=? AND id IS NULL");
                existing.bind(1, buffer);
                existing.bind(2, *local);
                if (existing.step()) {
                    sequence = existing.integer(0);
                    deleted = deleted || existing.integer(1) != 0;
                    received = existing.integer(2);
                    order = existing.integer(5);
                    oldSortTime = existing.integer(6);
                    if (const auto time = irc::parseTimestampParts(existing.text(7)))
                        oldNanoseconds = time->nanoseconds;
                    orderConfirmed = existing.integer(8);
                    if (!localEcho)
                        localEcho = existing.integer(3);
                }
            }
        if (confirmed)
            localEcho = 0;
        else if (message.own && !message.pending && message.sendStatus == SendStatus::Sent)
            localEcho = 2;
        const int64_t sortTime = message.timestamp > 0 ? message.timestamp : received;
        const auto parsedTime = irc::parseTimestampParts(message.time);
        const int64_t nanoseconds = parsedTime ? parsedTime->nanoseconds : 0;
        if (order < 0 || oldSortTime != sortTime || oldNanoseconds != nanoseconds) {
            Statement next(db, "SELECT COALESCE(MAX(tie_order),-1)+1 FROM messages "
                               "WHERE buffer=? AND sort_time=? AND server_nanoseconds(time)=? "
                               "AND seq<>?");
            next.bind(1, buffer);
            next.bind(2, sortTime);
            next.bind(3, nanoseconds);
            next.bind(4, sequence);
            if (next.step())
                order = next.integer(0);
            orderConfirmed = 0;
        }
        Statement write(
            db, sequence
                    ? "UPDATE messages SET "
                      "buffer=?,id=?,nick=?,text=?,time=?,reply=?,label=?,timestamp=?,"
                      "received_at=?,sort_time=?,own=?,pending=?,deleted=?,mention=MAX(mention,?),"
                      "action=?,presence=?,local_echo=?,activity=?,activity_target=?,"
                      "tie_order=?,tie_order_confirmed=?,"
                      "preview_origin=?,mention_nick=CASE WHEN ?<>'' THEN ? ELSE mention_nick END "
                      "WHERE seq=?"
                    : "INSERT INTO "
                      "messages(buffer,id,nick,text,time,reply,label,timestamp,"
                      "received_at,sort_time,own,pending,deleted,mention,action,"
                      "presence,local_echo,activity,activity_target,tie_order,tie_order_confirmed,"
                      "preview_origin,mention_nick) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        write.bind(1, buffer);
        if (message.id.empty())
            write.null(2);
        else
            write.bind(2, message.id);
        write.bind(3, message.nick);
        write.bind(4, deleted ? string{} : message.text);
        write.bind(5, message.time);
        write.bind(6, message.reply);
        write.bind(7, message.label);
        write.bind(8, message.timestamp);
        write.bind(9, received);
        write.bind(10, message.timestamp > 0 ? message.timestamp : received);
        write.bind(11, static_cast<int64_t>(message.own));
        write.bind(12, static_cast<int64_t>(message.pending));
        write.bind(13, static_cast<int64_t>(deleted));
        write.bind(14, static_cast<int64_t>(message.mention));
        write.bind(15, static_cast<int64_t>(message.action));
        write.bind(16, static_cast<int64_t>(message.presence));
        write.bind(17, static_cast<int64_t>(localEcho));
        write.bind(18, static_cast<int64_t>(message.activity));
        write.bind(19, message.activityTarget);
        write.bind(20, order);
        write.bind(21, orderConfirmed);
        write.bind(22, static_cast<int64_t>(message.previewOrigin));
        write.bind(23, message.mentionNick);
        if (sequence) {
            write.bind(24, message.mentionNick);
            write.bind(25, sequence);
        }
        write.step();
        if (!sequence)
            sequence = sqlite3_last_insert_rowid(db);
        if (message.own && !localEcho && !message.label.empty()) {
            Statement ghosts(db, "DELETE FROM messages WHERE buffer=? AND local_echo IN (1,2) AND "
                                 "label=? AND seq<>?");
            ghosts.bind(1, buffer);
            ghosts.bind(2, message.label);
            ghosts.bind(3, sequence);
            ghosts.step();
        }
        {
            Statement remove(db, "DELETE FROM reactions WHERE message=?");
            remove.bind(1, sequence);
            remove.step();
        }
        if (!deleted && !message.reactions.empty()) {
            Statement reaction(
                db, "INSERT OR IGNORE INTO reactions(message,emoji,nick,ordinal) VALUES(?,?,?,?)");
            for (const auto &[emoji, nicks] : message.reactions) {
                int64_t ordinal = 0;
                for (const auto &nick : nicks) {
                    reaction.bind(1, sequence);
                    reaction.bind(2, emoji);
                    reaction.bind(3, nick);
                    reaction.bind(4, ordinal++);
                    reaction.step();
                    reaction.reset();
                }
            }
        }
        trim();
        const bool retired = !completedSend.empty() &&
                             (confirmed || sendCovered(buffer, completedSend, completedParts));
        if (retired)
            retireSend(buffer, completedSend);
        transaction.commit();
        if (storedSequence)
            *storedSequence = sequence;
        if (storedOrder)
            *storedOrder = order;
        if (storedSortTime)
            *storedSortTime = sortTime;
        if (!message.mention && !message.own && !message.presence && !deleted) {
            const auto scanned = mentionScans.find(buffer);
            if (scanned != mentionScans.end())
                scanned->second.sequence = std::min(scanned->second.sequence, sequence - 1);
        }
        return retired;
    }
};
struct Storage::HistoryWrite::State {
    Storage::Impl &owner;
    Transaction transaction;
    int retentionDays, maxMessages;
    size_t invalidationCount;
    int64_t insertedAfter = 0;
    bool committed = false;
    explicit State(Storage::Impl &impl)
        : owner(impl), transaction(impl.db), retentionDays(impl.retentionDays),
          maxMessages(impl.maxMessages), invalidationCount(impl.historyInvalidations.size()) {
        Statement latest(impl.db, "SELECT COALESCE(MAX(seq),0) FROM messages");
        if (latest.step())
            insertedAfter = latest.integer(0);
        ++owner.historyWriteDepth;
    }
    bool depthHeld = true;
    ~State() {
        if (depthHeld)
            --owner.historyWriteDepth;
        if (!committed) {
            // Derived scan caches are cheap to rebuild; never retain rolled-back sequences.
            owner.mentionScans.clear();
            owner.retentionDays = retentionDays;
            owner.maxMessages = maxMessages;
            owner.historyInvalidations.resize(invalidationCount);
        }
    }
};
Storage::HistoryWrite::HistoryWrite(Storage &storage)
    : state(std::make_unique<State>(*storage.impl)) {}
Storage::HistoryWrite::~HistoryWrite() = default;
void Storage::HistoryWrite::commit() {
    if (state->owner.historyWriteDepth == 1)
        state->owner.trim(true);
    state->transaction.commit();
    state->committed = true;
    --state->owner.historyWriteDepth;
    state->depthHeld = false;
}
vector<std::pair<int64_t, int64_t>>
Storage::HistoryWrite::reconcileOrder(const string &buffer, const vector<string> &canonicalIds,
                                      bool prepend, const vector<string> &existingCanonicalOrder) {
    if (state->committed)
        fail("cannot reconcile history order after its write commits");
    if (canonicalIds.empty())
        return {};
    using Cohort = std::pair<int64_t, int64_t>;
    map<Cohort, vector<int64_t>> incoming, nativeExisting;
    Statement lookup(state->owner.db,
                     "SELECT seq,sort_time,server_nanoseconds(time),time FROM messages "
                     "WHERE buffer=? AND id=?");
    Statement anonymous(state->owner.db,
                        "SELECT seq,sort_time,server_nanoseconds(time),time FROM messages "
                        "WHERE buffer=? AND seq=? AND id IS NULL");
    auto collect = [&](const vector<string> &ids, map<Cohort, vector<int64_t>> &destination) {
        set<int64_t> seen;
        for (const auto &id : ids) {
            lookup.bind(1, buffer);
            lookup.bind(2, id);
            if (lookup.step()) {
                if (irc::parseTimestampParts(lookup.text(3))) {
                    const auto sequence = lookup.integer(0);
                    if (seen.insert(sequence).second)
                        destination[{lookup.integer(1), lookup.integer(2)}].push_back(sequence);
                }
            } else if (const auto sequence = localSequence(id)) {
                anonymous.bind(1, buffer);
                anonymous.bind(2, *sequence);
                if (anonymous.step() && irc::parseTimestampParts(anonymous.text(3))) {
                    const auto storedSequence = anonymous.integer(0);
                    if (seen.insert(storedSequence).second)
                        destination[{anonymous.integer(1), anonymous.integer(2)}].push_back(
                            storedSequence);
                }
                anonymous.reset();
            }
            lookup.reset();
        }
    };
    collect(canonicalIds, incoming);
    collect(existingCanonicalOrder, nativeExisting);
    auto insertMissing = [](vector<int64_t> &merged, const vector<int64_t> &ordered, bool atFront) {
        for (size_t i = 0; i < ordered.size(); ++i) {
            const auto sequence = ordered[i];
            if (std::find(merged.begin(), merged.end(), sequence) != merged.end())
                continue;
            size_t position = atFront ? 0 : merged.size();
            bool anchored = false;
            for (size_t previous = i; previous > 0; --previous) {
                const auto found = std::find(merged.begin(), merged.end(), ordered[previous - 1]);
                if (found != merged.end()) {
                    position = static_cast<size_t>(found - merged.begin()) + 1;
                    anchored = true;
                    break;
                }
            }
            if (!anchored)
                for (size_t next = i + 1; next < ordered.size(); ++next) {
                    const auto found = std::find(merged.begin(), merged.end(), ordered[next]);
                    if (found != merged.end()) {
                        position = static_cast<size_t>(found - merged.begin());
                        break;
                    }
                }
            merged.insert(merged.begin() + static_cast<std::ptrdiff_t>(position), sequence);
        }
    };
    vector<std::pair<int64_t, int64_t>> ranks;
    for (const auto &[cohort, wire] : incoming) {
        const set<int64_t> wireSet(wire.begin(), wire.end());
        Statement rows(state->owner.db,
                       "SELECT seq,tie_order_confirmed FROM messages WHERE buffer=? AND "
                       "sort_time=? AND server_nanoseconds(time)=? ORDER BY tie_order,seq");
        rows.bind(1, buffer);
        rows.bind(2, cohort.first);
        rows.bind(3, cohort.second);
        vector<int64_t> existing;
        map<int64_t, bool> confirmed;
        while (rows.step()) {
            const auto sequence = rows.integer(0);
            if (sequence <= state->insertedAfter)
                existing.push_back(sequence);
            if (wireSet.contains(sequence))
                confirmed.emplace(sequence, rows.integer(1) != 0);
        }
        if (const auto native = nativeExisting.find(cohort); native != nativeExisting.end())
            insertMissing(existing, native->second, false);
        vector<int64_t> common, existingCommon;
        for (auto sequence : wire)
            if (std::find(existing.begin(), existing.end(), sequence) != existing.end())
                common.push_back(sequence);
        for (auto sequence : existing)
            if (wireSet.contains(sequence))
                existingCommon.push_back(sequence);
        const bool conflict = common != existingCommon &&
                              std::all_of(common.begin(), common.end(),
                                          [&](auto sequence) { return confirmed.at(sequence); });
        auto merged = std::move(existing);
        insertMissing(merged, wire, prepend);
        // Confirmed overlap ordering is sticky; contradictory later playback cannot oscillate it.
        if (!conflict) {
            size_t next = 0;
            for (auto &sequence : merged)
                if (wireSet.contains(sequence))
                    sequence = wire[next++];
        }
        Statement update(state->owner.db,
                         "UPDATE messages SET tie_order=?,tie_order_confirmed="
                         "CASE WHEN ? THEN 1 ELSE tie_order_confirmed END WHERE seq=? "
                         "AND (tie_order<>? OR (? AND tie_order_confirmed=0))");
        for (size_t i = 0; i < merged.size(); ++i) {
            const auto sequence = merged[i];
            const auto rank = static_cast<int64_t>(i);
            const int64_t incomingRow = wireSet.contains(sequence);
            update.bind(1, rank);
            update.bind(2, incomingRow);
            update.bind(3, sequence);
            update.bind(4, rank);
            update.bind(5, incomingRow);
            update.step();
            update.reset();
            ranks.emplace_back(sequence, rank);
        }
    }
    std::sort(ranks.begin(), ranks.end());
    return ranks;
}
Storage::HistoryWrite Storage::historyWrite() { return HistoryWrite(*this); }
vector<string> Storage::takeHistoryInvalidations() {
    if (!sqlite3_get_autocommit(impl->db))
        fail("history invalidations cannot be drained before the outer write commits");
    vector<string> invalidations;
    invalidations.swap(impl->historyInvalidations);
    std::sort(invalidations.begin(), invalidations.end());
    invalidations.erase(std::unique(invalidations.begin(), invalidations.end()),
                        invalidations.end());
    return invalidations;
}
HistoryDiscovery Storage::historyDiscovery(const string &server) {
    Statement query(impl->db, "SELECT watermark,backfill_upper,backfill_complete "
                              "FROM history_discovery WHERE server=?");
    query.bind(1, server);
    if (!query.step())
        return {};
    return {query.text(0), query.text(1), query.integer(2) != 0};
}
void Storage::saveHistoryDiscovery(const string &server, const HistoryDiscovery &discovery) {
    Statement write(impl->db, "INSERT INTO history_discovery VALUES(?,?,?,?) "
                              "ON CONFLICT(server) DO UPDATE SET watermark=excluded.watermark,"
                              "backfill_upper=excluded.backfill_upper,"
                              "backfill_complete=excluded.backfill_complete");
    write.bind(1, server);
    write.bind(2, discovery.watermark);
    write.bind(3, discovery.backfillUpper);
    write.bind(4, static_cast<int64_t>(discovery.backfillComplete));
    write.step();
}
void Storage::loadHistoryState(Buffer &buffer) {
    buffer.historyState = {};
    Statement query(impl->db, "SELECT oldest_id,oldest_time,newest_id,newest_time,beginning "
                              "FROM history_state WHERE buffer=?");
    query.bind(1, buffer.id);
    if (query.step()) {
        buffer.historyState.oldest = {query.text(0), query.text(1)};
        buffer.historyState.newest = {query.text(2), query.text(3)};
        buffer.historyState.beginning = query.integer(4) != 0;
    }
    Statement gaps(impl->db, "SELECT id,older_id,older_time,newer_id,newer_time,unavailable "
                             "FROM history_gaps WHERE buffer=? ORDER BY id");
    gaps.bind(1, buffer.id);
    while (gaps.step())
        buffer.historyState.gaps.push_back({gaps.integer(0),
                                            {gaps.text(1), gaps.text(2)},
                                            {gaps.text(3), gaps.text(4)},
                                            gaps.integer(5) != 0});
    bool repaired = false;
    const auto repair = [&](HistoryCursor &cursor, bool newer, bool fallback) {
        if (cursor.id.empty())
            return;
        Statement presence(impl->db, "SELECT seq FROM messages WHERE buffer=? AND presence=1 "
                                     "AND (id=? OR (id IS NULL AND seq=?))");
        presence.bind(1, buffer.id);
        presence.bind(2, cursor.id);
        presence.bind(3, localSequence(cursor.id).value_or(0));
        if (!presence.step())
            return;
        const auto sequence = presence.integer(0);
        const auto select = [&](bool after) -> std::optional<HistoryCursor> {
            const string comparison = after ? ">=" : "<=";
            const string order = after ? " ASC" : " DESC";
            const string sql =
                "SELECT COALESCE(id,'local:' || seq),time FROM messages WHERE buffer=? "
                "AND presence=0 AND pending=0 AND "
                "(sort_time,server_nanoseconds(time),tie_order,seq) " +
                comparison +
                " (SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                "WHERE seq=?) ORDER BY sort_time" +
                order + ",server_nanoseconds(time)" + order + ",tie_order" + order + ",seq" + order;
            Statement content(impl->db, sql.c_str());
            content.bind(1, buffer.id);
            content.bind(2, sequence);
            while (content.step()) {
                HistoryCursor candidate{content.text(0), content.text(1)};
                if ((!candidate.id.starts_with("local:") && !candidate.id.starts_with("local-")) ||
                    irc::parseTimestampParts(candidate.time))
                    return candidate;
            }
            return {};
        };
        auto replacement = select(newer);
        if (!replacement && fallback)
            replacement = select(!newer);
        if (replacement)
            cursor = *replacement;
        else
            cursor.id.clear(); // Preserve the unknown interval rather than discard its gap.
        repaired = true;
    };
    repair(buffer.historyState.oldest, false, true);
    repair(buffer.historyState.newest, false, false);
    for (auto &gap : buffer.historyState.gaps) {
        repair(gap.older, false, false);
        repair(gap.newer, true, false);
    }
    if (repaired) {
        buffer.historyState.beginning = false;
        saveHistoryState(buffer);
    }
}
void Storage::saveHistoryState(Buffer &buffer) {
    if (buffer.id.empty())
        fail("cannot store history state without a buffer ID");
    Transaction transaction(impl->db);
    const auto &history = buffer.historyState;
    Statement write(impl->db, "INSERT INTO history_state VALUES(?,?,?,?,?,?) "
                              "ON CONFLICT(buffer) DO UPDATE SET oldest_id=excluded.oldest_id,"
                              "oldest_time=excluded.oldest_time,newest_id=excluded.newest_id,"
                              "newest_time=excluded.newest_time,beginning=excluded.beginning");
    write.bind(1, buffer.id);
    write.bind(2, history.oldest.id);
    write.bind(3, history.oldest.time);
    write.bind(4, history.newest.id);
    write.bind(5, history.newest.time);
    write.bind(6, static_cast<int64_t>(history.beginning));
    write.step();
    // Keep durable IDs stable: UI actions refer to IDs, never vector positions.
    vector<int64_t> ids;
    ids.reserve(history.gaps.size());
    for (const auto &gap : history.gaps) {
        if (gap.id < 0)
            fail("invalid history gap ID");
        if (gap.id) {
            Statement owner(impl->db, "SELECT buffer FROM history_gaps WHERE id=?");
            owner.bind(1, gap.id);
            if (owner.step() && owner.text(0) != buffer.id)
                fail("history gap belongs to another buffer");
        }
        Statement gapWrite(impl->db,
                           "INSERT INTO history_gaps VALUES(NULLIF(?,0),?,?,?,?,?,?) "
                           "ON CONFLICT(id) DO UPDATE SET older_id=excluded.older_id,"
                           "older_time=excluded.older_time,newer_id=excluded.newer_id,"
                           "newer_time=excluded.newer_time,unavailable=excluded.unavailable");
        gapWrite.bind(1, gap.id);
        gapWrite.bind(2, buffer.id);
        gapWrite.bind(3, gap.older.id);
        gapWrite.bind(4, gap.older.time);
        gapWrite.bind(5, gap.newer.id);
        gapWrite.bind(6, gap.newer.time);
        gapWrite.bind(7, static_cast<int64_t>(gap.unavailable));
        gapWrite.step();
        ids.push_back(gap.id ? gap.id : sqlite3_last_insert_rowid(impl->db));
    }
    Statement existing(impl->db, "SELECT id FROM history_gaps WHERE buffer=?");
    existing.bind(1, buffer.id);
    vector<int64_t> removed;
    while (existing.step())
        if (std::find(ids.begin(), ids.end(), existing.integer(0)) == ids.end())
            removed.push_back(existing.integer(0));
    for (auto id : removed) {
        Statement erase(impl->db, "DELETE FROM history_gaps WHERE id=?");
        erase.bind(1, id);
        erase.step();
    }
    transaction.commit();
    for (size_t i = 0; i < ids.size(); ++i)
        buffer.historyState.gaps[i].id = ids[i];
}
std::optional<string> Storage::historyDiscarded(const string &buffer) {
    Statement query(impl->db, "SELECT discarded_at FROM closed_buffers WHERE id=?");
    query.bind(1, buffer);
    if (query.step())
        return query.text(0);
    return {};
}

Storage::Storage(bool exclusiveWriter, std::stop_token credentialStop)
    : impl(std::make_unique<Impl>(exclusiveWriter, std::move(credentialStop))) {}
Storage::~Storage() = default;
string Storage::configDir() const { return impl->config.string(); }
string Storage::serverPassword(const ServerConfig &server, std::stop_token stop) {
    if (server.passwordRef.empty())
        return server.password;
    KeyringOperation operation{std::move(stop)};
    auto password = keyringPassword(operation, server.passwordRef, serverScope, "Server PASS");
    if (profileFraming(password) ||
        5 + password.size() + (profileTrailing(password) ? 1 : 0) > 510)
        fail("Server PASS in the system keyring is not a valid IRC password. Re-enter it in "
             "Settings.");
    return password;
}
string Storage::identityPassword(const Identity &identity, std::stop_token stop) {
    return identityPassword(identity.password, identity.passwordRef, std::move(stop));
}
string Storage::identityPassword(const string &password, const string &reference,
                                 std::stop_token stop) {
    if (reference.empty())
        return password;
    KeyringOperation operation{std::move(stop)};
    return keyringPassword(operation, reference, identityScope, "Identity password");
}
bool Storage::hasUploadPassword(const UploadConfig &config) {
    return uploadUsesPassword(config.provider) &&
           (!config.passwordRef.empty() || !config.password.empty());
}
string Storage::uploadPassword(const UploadConfig &config, std::stop_token stop) {
    if (!uploadUsesPassword(config.provider))
        return {};
    if (config.passwordRef.empty())
        return config.password;
    KeyringOperation operation{std::move(stop)};
    return keyringPassword(operation, config.passwordRef, uploadPasswordScope(config),
                           "Upload password");
}
uint64_t Storage::revision() const {
    return static_cast<uint64_t>(sqlite3_total_changes64(impl->db));
}
std::optional<Buffer> Storage::sourceBuffer(const string &id) {
    Statement query(impl->db, "SELECT id,server,target,title,kind,muted,archived,read_marker FROM "
                              "buffers WHERE id=? AND server<>'' AND target<>'' AND "
                              "kind IN ('channel','query') AND target<>'*server*'");
    query.bind(1, id);
    if (!query.step())
        return {};
    Buffer buffer;
    buffer.id = query.text(0);
    buffer.server = query.text(1);
    buffer.target = query.text(2);
    buffer.title = query.text(3);
    buffer.kind = query.text(4);
    buffer.setConversationNotificationLevel(static_cast<NotificationLevel>(query.integer(5)));
    buffer.archived = query.integer(6) != 0;
    buffer.readMarker = query.text(7);
    return buffer;
}
vector<Message> Storage::collection(
    const Model &model, Collection kind, const CollectionFilter &filter,
    const std::function<bool(const string &, std::string_view)> &unredacted) {
    const bool reactions = kind == Collection::Reactions;
    string sql =
        "SELECT m.seq,COALESCE(m.id,'local:' || m.seq),m.nick,m.text,m.time,m.reply,m.label,"
        "m.timestamp,m.own,m.pending,m.deleted,m.mention,m.action,m.presence,m.local_echo,"
        "m.activity,m.activity_target,m.sort_time,m.tie_order,m.mention_nick,"
        "b.id,b.server,b.target,b.kind";
    if (reactions)
        sql += ",r.actor,r.emoji,r.added_at,r.added_time,r.added_seq";
    sql += " FROM messages m JOIN buffers b ON b.id=m.buffer ";
    if (kind == Collection::Bookmarks)
        sql += "JOIN bookmarks k ON k.message=m.seq ";
    if (reactions)
        sql += "JOIN reaction_activity r ON r.message=m.seq AND r.active=1 ";
    sql += "WHERE b.kind IN ('channel','query') AND b.server<>'' AND b.target<>'' "
           "AND b.target<>'*server*' AND m.deleted=0 AND m.presence=0 AND m.pending=0 "
           "AND NOT (m.own=1 AND m.local_echo=1) AND m.nick<>'' "
           "AND (?1='' OR b.server=?1) AND m.sort_time>=?2 ";
    if (kind == Collection::Search)
        sql += "AND (?3='' OR instr(lower(m.text),lower(?3))>0) ";
    sql += reactions ? "AND m.own=1 ORDER BY r.added_at DESC,"
                       "server_nanoseconds(r.added_time) DESC,r.added_seq DESC"
           : kind == Collection::Bookmarks ? "ORDER BY k.saved_at DESC,m.seq DESC"
           : "ORDER BY m.sort_time DESC,server_nanoseconds(m.time) DESC,m.tie_order DESC,m.seq DESC";
    Statement query(impl->db, sql.c_str());
    query.bind(1, filter.server);
    query.bind(2, model.settings.retentionDays > 0
                      ? nowSeconds() - int64_t(model.settings.retentionDays) * 86400
                      : std::numeric_limits<int64_t>::min());
    if (kind == Collection::Search)
        query.bind(3, filter.text);
    vector<Message> rows;
    Buffer source;
    // Apply the source policy before counting rows toward the result limit.
    while (rows.size() < 500 && query.step()) {
        source.id.assign(query.textView(20));
        source.server.assign(query.textView(21));
        source.target.assign(query.textView(22));
        source.kind.assign(query.textView(23));
        const auto sender = query.textView(reactions ? 24 : 2);
        if (!collectionMatches(model, filter, source, sender) ||
            !sourceBodyVisible(model, source, query.textView(2), query.integer(8) != 0) ||
            (reactions && !sourceBodyVisible(model, source, sender)) ||
            (unredacted && !unredacted(source.id, query.textView(1))))
            continue;
        auto row = storedMessage(impl->db, query, false);
        row.sourceId = std::move(row.id);
        row.sourceBuffer = source.id;
        row.sourceServer = source.server;
        row.sourceTarget = source.target;
        row.id = std::to_string(row.sourceBuffer.size()) + ":" + row.sourceBuffer + row.sourceId;
        if (reactions) {
            row.reactionActor.assign(sender);
            row.reactionEmoji = query.text(25);
            row.historyOrder = query.integer(28);
            row.id = "reaction:" + std::to_string(row.historyOrder);
            row.timestamp = row.orderingTimestamp = query.integer(26);
            row.time = query.text(27);
        }
        row.sendStatus = SendStatus::None;
        rows.push_back(std::move(row));
    }
    return rows;
}

bool Storage::toggleBookmark(const string &buffer, const string &id, bool removeOnly) {
    const auto row = messagePosition(buffer, id);
    if (!row)
        return false;
    Transaction transaction(impl->db);
    Statement remove(impl->db, "DELETE FROM bookmarks WHERE message=?");
    remove.bind(1, row->first);
    remove.step();
    const bool add = !removeOnly && !sqlite3_changes(impl->db);
    bool saved = false;
    if (add) {
        Statement insert(impl->db, "INSERT INTO bookmarks SELECT seq,? FROM messages WHERE seq=? "
                                   "AND deleted=0 AND presence=0 AND pending=0 AND nick<>'' "
                                   "AND NOT (own=1 AND local_echo=1)");
        insert.bind(1, nowSeconds());
        insert.bind(2, row->first);
        insert.step();
        saved = sqlite3_changes(impl->db) != 0;
    }
    transaction.commit();
    return saved;
}

std::optional<bool> Storage::recordReaction(const string &buffer, const Message &message,
                                            const Event &event, const string &actorKey) {
    const auto position = messagePosition(buffer, message.id);
    if (!position)
        return {};
    const auto sequence = position->first;
    const auto removal = event.tags.find("remove");
    const bool active = removal == event.tags.end() ||
                        (removal->second != "1" && removal->second != "true");
    const auto parsed = irc::parseTimestampParts(event.time);
    const auto at = parsed ? parsed->seconds
                    : event.timestamp > 0 ? event.timestamp
                    : event.history ? 0 : nowSeconds();
    const string time = parsed ? event.time : string{};
    string key;
    if (auto id = event.tags.find("msgid"); id != event.tags.end() && !id->second.empty())
        key = "id:" + id->second;
    else if (parsed || event.timestamp > 0)
        key = "time:" + std::to_string(at) + ":" +
              std::to_string(parsed ? parsed->nanoseconds : 0) + ":" + (active ? "1" : "0") +
              ":" + std::to_string(actorKey.size()) + ":" + actorKey + event.text;
    else if (event.history)
        return {};
    Transaction transaction(impl->db);
    Statement seen(impl->db, "INSERT OR IGNORE INTO reaction_events(message,event_key) VALUES(?,?)");
    seen.bind(1, sequence);
    if (key.empty())
        seen.null(2);
    else
        seen.bind(2, key);
    seen.step();
    if (!sqlite3_changes(impl->db))
        return {};
    const auto eventSequence = sqlite3_last_insert_rowid(impl->db);
    Statement write(
        impl->db, "INSERT INTO reaction_activity VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?6,?7,?8) "
                  "ON CONFLICT(message,emoji,actor_key) DO UPDATE SET "
                  "actor=CASE WHEN active<>excluded.active THEN excluded.actor ELSE actor END,"
                  "added_at=CASE WHEN active<>excluded.active THEN excluded.added_at ELSE added_at END,"
                  "added_time=CASE WHEN active<>excluded.active THEN excluded.added_time ELSE added_time END,"
                  "added_seq=CASE WHEN active<>excluded.active THEN excluded.added_seq ELSE added_seq END,"
                  "active=excluded.active,event_at=excluded.event_at,event_time=excluded.event_time,"
                  "event_seq=excluded.event_seq "
                  "WHERE (excluded.event_at,server_nanoseconds(excluded.event_time),excluded.event_seq) > "
                  "(event_at,server_nanoseconds(event_time),event_seq)");
    write.bind(1, sequence);
    write.bind(2, event.text);
    write.bind(3, actorKey);
    write.bind(4, event.nick);
    write.bind(5, int64_t(active));
    write.bind(6, at);
    write.bind(7, time);
    write.bind(8, eventSequence);
    write.step();
    const bool accepted = sqlite3_changes(impl->db) != 0;
    transaction.commit();
    if (!accepted)
        return {};
    return active;
}

string Storage::nickNote(const string &server, const string &nickKey) {
    Statement read(impl->db, "SELECT note FROM nick_notes WHERE server=? AND nick=?");
    read.bind(1, server);
    read.bind(2, nickKey);
    return read.step() ? read.text(0) : string{};
}

void Storage::saveNickNote(const string &server, const string &nickKey, const string &note) {
    Statement write(impl->db, note.empty() ? "DELETE FROM nick_notes WHERE server=? AND nick=?"
                                          : "INSERT INTO nick_notes VALUES(?,?,?) ON CONFLICT "
                                            "(server,nick) DO UPDATE SET note=excluded.note");
    write.bind(1, server);
    write.bind(2, nickKey);
    if (!note.empty())
        write.bind(3, note);
    write.step();
}

map<string, Buffer> Storage::mentionSources(const map<string, Network> &networks) {
    map<string, Buffer> sources;
    vector<std::pair<string, Impl::MentionScan>> scans;
    Transaction transaction(impl->db);
    Statement buffers(impl->db, "SELECT id FROM buffers WHERE server<>'' AND target<>'' "
                                "AND kind IN ('channel','query') AND target<>'*server*' "
                                "ORDER BY id");
    Statement mark(impl->db, "UPDATE messages SET mention=1,mention_nick=? WHERE seq=?");
    while (buffers.step()) {
        auto source = sourceBuffer(buffers.text(0));
        if (!source)
            continue;
        const auto network = networks.find(source->server);
        const bool classify = network != networks.end() && !network->second.nick.empty();
        Impl::MentionScan scan;
        if (classify) {
            const auto previous = impl->mentionScans.find(source->id);
            if (previous != impl->mentionScans.end() &&
                previous->second.nick == network->second.nick &&
                previous->second.mapping == network->second.caseMapping)
                scan = previous->second;
            scan.nick = network->second.nick;
            scan.mapping = network->second.caseMapping;
        }
        Statement rows(impl->db,
                       "SELECT seq,COALESCE(id,'local:' || seq),nick,text,time,reply,label,"
                       "timestamp,own,pending,deleted,mention,action,presence,local_echo,"
                       "activity,activity_target,sort_time,tie_order,mention_nick,preview_origin "
                       "FROM messages "
                       "WHERE buffer=? AND own=0 "
                       "AND presence=0 AND deleted=0 AND (mention<>0 OR (?=1 AND seq>?)) "
                       "ORDER BY sort_time,server_nanoseconds(time),tie_order,seq");
        rows.bind(1, source->id);
        rows.bind(2, static_cast<int64_t>(classify));
        rows.bind(3, scan.sequence);
        while (rows.step()) {
            scan.sequence = std::max(scan.sequence, rows.integer(0));
            auto message = storedMessage(impl->db, rows);
            if (!message.mention || message.mentionNick.empty()) {
                const bool matched =
                    classify && actualNickMention(message.text, network->second.nick,
                                                  network->second.caseMapping);
                if (!message.mention && !matched)
                    continue;
                if (matched) {
                    message.mentionNick = network->second.nick;
                    mark.bind(1, message.mentionNick);
                    mark.bind(2, message.storageSequence);
                    mark.step();
                    mark.reset();
                }
            }
            message.mention = true;
            source->messages.push_back(std::move(message));
        }
        if (classify)
            scans.emplace_back(source->id, std::move(scan));
        if (!source->messages.empty()) {
            const string id = source->id;
            sources.emplace(id, std::move(*source));
        }
    }
    transaction.commit();
    for (auto &[id, scan] : scans)
        impl->mentionScans.insert_or_assign(id, std::move(scan));
    return sources;
}
Buffer Storage::chatSummaries() {
    Buffer archive;
    archive.id = ChatSummariesBufferId;
    archive.kind = "summary";
    archive.title = archive.target = "Chat Summaries";
    Statement query(impl->db, "SELECT seq,source_buffer,source_target,timestamp,markdown "
                              "FROM chat_summaries ORDER BY seq");
    while (query.step()) {
        auto &row = archive.messages.emplace_back();
        row.id = chatSummaryId(query.integer(0));
        row.sourceBuffer = query.text(1);
        row.sourceTarget = query.text(2);
        row.timestamp = query.integer(3);
        row.text = query.text(4);
    }
    return archive;
}

Message Storage::saveChatSummary(const string &sourceBuffer, const string &sourceTarget,
                                 const string &markdown, int64_t timestamp) {
    Message row;
    row.sourceBuffer = sourceBuffer;
    row.sourceTarget = sourceTarget;
    row.text = markdown;
    row.timestamp = timestamp;
    Statement insert(impl->db, "INSERT INTO chat_summaries(source_buffer,source_target,timestamp,"
                               "markdown) VALUES(?,?,?,?)");
    insert.bind(1, sourceBuffer);
    insert.bind(2, sourceTarget);
    insert.bind(3, timestamp);
    insert.bind(4, markdown);
    insert.step();
    row.id = chatSummaryId(sqlite3_last_insert_rowid(impl->db));
    return row;
}

void Storage::load(Model &model) {
    Model loaded;
    loaded.settings = defaultSettings();
    const fs::path profiles = impl->config / "config.toml",
                   preferences = impl->config / "settings.toml";
    impl->configSafe = false;
    bool migrateProfiles = false, migrateSettings = false;
    toml::table profileInput, settingsInput;
    try {
        loaded.firstRun = !fs::exists(profiles);
        const bool hasPreferences = fs::exists(preferences);
        if (!loaded.firstRun && ::chmod(profiles.c_str(), 0600) != 0)
            systemFail("secure configuration", profiles);
        if (hasPreferences && ::chmod(preferences.c_str(), 0600) != 0)
            systemFail("secure settings", preferences);
        if (!loaded.firstRun) {
            profileInput = toml::parse_file(profiles.string());
            parseProfiles(profileInput, loaded, migrateProfiles);
        } else {
            loaded.identities.emplace_back();
            loaded.servers.emplace_back();
        }
        if (hasPreferences) {
            settingsInput = toml::parse_file(preferences.string());
            parseSettings(settingsInput, loaded.settings, migrateSettings);
        }
        validate(loaded.settings);
    } catch (const toml::parse_error &error) {
        std::ostringstream detail;
        detail << error;
        fail("cannot parse configuration; existing files were preserved: " + detail.str());
    } catch (const fs::filesystem_error &error) {
        fail(error.what());
    }
    if (migrateProfiles || migrateSettings) {
        try {
            KeyringOperation keyring{impl->credentialStop};
            PasswordWrites profilePasswords(keyring), uploadPasswords(keyring);
            if (migrateProfiles) {
                auto migrateRows = [&](const char *name, auto &entries, const char *scope,
                                       const char *label) {
                    if (auto *rows = profileInput[name].as_array())
                        for (std::size_t i = 0; i < rows->size(); ++i)
                            migratePassword(*(*rows)[i].as_table(), entries[i].password,
                                            entries[i].passwordRef, profilePasswords, scope, label);
                };
                migrateRows("identity", loaded.identities, identityScope, "Identity password");
                migrateRows("server", loaded.servers, serverScope, "Server PASS");
            }
            if (migrateSettings) {
                auto &config = loaded.settings.uploads;
                migratePassword(*settingsInput["uploads"].as_table(), config.password,
                                config.passwordRef, uploadPasswords, uploadPasswordScope(config),
                                "Upload password");
            }
            if (migrateProfiles) {
                atomicWrite(profiles, formatted(profileInput), impl->configDirectorySyncPending);
                profilePasswords.commit();
            }
            if (migrateSettings) {
                atomicWrite(preferences, formatted(settingsInput), impl->configDirectorySyncPending);
                uploadPasswords.commit();
            }
        } catch (const std::exception &error) {
            loaded.credentialMigrationError =
                string("Could not migrate saved passwords to the system keyring. ") + error.what();
        }
    }
    impl->configSafe = true;
    prune(loaded.settings);
    Transaction recovery(impl->db);
    {
        Statement query(
            impl->db,
            "SELECT id,server,target,title,kind,draft,topic,read_marker,unread,muted,archived FROM "
            "buffers WHERE NOT EXISTS (SELECT 1 FROM closed_buffers WHERE "
            "closed_buffers.id=buffers.id) ORDER BY id");
        while (query.step()) {
            Buffer buffer;
            buffer.id = query.text(0);
            buffer.server = query.text(1);
            buffer.target = query.text(2);
            buffer.title = query.text(3);
            buffer.kind = query.text(4);
            buffer.draft = query.text(5);
            buffer.topic = query.text(6);
            buffer.readMarker = query.text(7);
            buffer.unread = static_cast<int>(
                std::clamp<int64_t>(query.integer(8), 0, std::numeric_limits<int>::max()));
            buffer.setConversationNotificationLevel(static_cast<NotificationLevel>(query.integer(9)));
            buffer.archived = query.integer(10) != 0;
            loaded.buffers.emplace(buffer.id, std::move(buffer));
        }
    }
    // A crash before save() must not orphan durable messages or queued submissions.
    {
        Statement query(impl->db,
                        "SELECT id FROM (SELECT buffer AS id FROM messages UNION SELECT buffer "
                        "AS id FROM queued_sends) AS orphan WHERE NOT EXISTS (SELECT 1 FROM "
                        "closed_buffers WHERE closed_buffers.id=orphan.id)");
        while (query.step()) {
            const string id = query.text(0);
            if (loaded.buffers.contains(id))
                continue;
            Buffer buffer;
            buffer.id = id;
            const auto slash = id.find('/');
            if (slash != string::npos) {
                buffer.server = id.substr(0, slash);
                buffer.target = id.substr(slash + 1);
            }
            buffer.title = buffer.target;
            if (buffer.target == "*server*")
                buffer.kind = "server";
            loaded.buffers.emplace(id, std::move(buffer));
        }
    }
    {
        Statement closed(impl->db, "SELECT id FROM closed_buffers");
        while (closed.step())
            std::erase(loaded.settings.pinnedBuffers, closed.text(0));
    }
    {
        map<string, string> drafts;
        {
            Statement queued(impl->db,
                             "SELECT buffer,label,text FROM queued_sends WHERE NOT EXISTS "
                             "(SELECT 1 FROM closed_buffers WHERE closed_buffers.id="
                             "queued_sends.buffer) ORDER BY seq");
            while (queued.step()) {
                const string id = queued.text(0), label = queued.text(1), text = queued.text(2);
                auto &draft = drafts[id];
                if (!draft.empty() && !text.empty())
                    draft += '\n';
                draft += text;
                impl->removeSendGhosts(id, label);
            }
        }
        for (auto &[id, draft] : drafts) {
            auto &buffer = loaded.buffers.at(id);
            if (!draft.empty() && !buffer.draft.empty())
                draft += '\n';
            draft += buffer.draft;
            buffer.draft = std::move(draft);
            impl->writeBuffer(buffer);
        }
        // Closed buffers intentionally discard backups without being reconstructed.
        execute(impl->db, "DELETE FROM queued_sends");
    }
    recovery.commit();
    for (auto &[id, buffer] : loaded.buffers) {
        loadHistoryState(buffer);
        seedChatActivity(buffer);
        const bool contentOnly = buffer.kind == "channel" || buffer.kind == "query";
        Statement query(
            impl->db,
            "SELECT seq,COALESCE(id,'local:' || seq),nick,text,time,reply,label,"
            "timestamp,own,(pending OR (own=1 AND local_echo=1)),deleted,mention,"
            "action,presence,local_echo,activity,activity_target,sort_time,tie_order,mention_nick,"
            "preview_origin "
            "FROM "
            "messages WHERE seq IN "
            "(SELECT seq FROM (SELECT seq FROM messages WHERE buffer=?1 "
            "AND (?2=0 OR (presence=0 AND NOT(own=1 AND local_echo=1))) ORDER BY "
            "sort_time DESC,server_nanoseconds(time) DESC,tie_order DESC,seq DESC LIMIT 200) "
            "UNION SELECT seq FROM messages WHERE buffer=?1 AND own=1 AND "
            "local_echo=1) ORDER BY sort_time,server_nanoseconds(time),tie_order,seq");
        query.bind(1, id);
        query.bind(2, static_cast<int64_t>(contentOnly));
        while (query.step())
            buffer.messages.push_back(storedMessage(impl->db, query));
    }
    auto summaries = chatSummaries();
    if (!summaries.messages.empty())
        loaded.buffers.emplace(summaries.id, std::move(summaries));
    {
        Statement query(impl->db, "SELECT value FROM meta WHERE key='active_buffer'");
        if (query.step())
            loaded.activeBuffer = query.text(0);
    }
    if (!loaded.buffers.contains(loaded.activeBuffer))
        loaded.activeBuffer = loaded.buffers.empty() ? string{} : loaded.buffers.begin()->first;
    model.identities = std::move(loaded.identities);
    model.servers = std::move(loaded.servers);
    model.settings = std::move(loaded.settings);
    model.credentialMigrationError = std::move(loaded.credentialMigrationError);
    model.buffers = std::move(loaded.buffers);
    model.activeBuffer = std::move(loaded.activeBuffer);
    model.firstRun = loaded.firstRun;
}
void Storage::seedChatActivity(Buffer &buffer, bool initialize) {
    if (buffer.kind != "channel" && buffer.kind != "query")
        return;
    if (initialize) {
        buffer.chatReplaySequences.clear();
        buffer.replayChatKeys.clear();
    }
    buffer.lastChatTimestamp = buffer.lastChatSequence = 0;
    buffer.lastChatTime.clear();
    buffer.lastChatId.clear();
    Statement latest(impl->db,
                     "SELECT sort_time,time,seq,COALESCE(id,'local:' || seq) FROM messages "
                     "WHERE buffer=? AND presence=0 AND deleted=0 ORDER BY sort_time DESC,"
                     "server_nanoseconds(time) DESC,seq DESC");
    latest.bind(1, buffer.id);
    while (latest.step()) {
        if (buffer.chatReplaySequences.contains(latest.integer(2)))
            continue;
        buffer.lastChatTimestamp = latest.integer(0);
        buffer.lastChatTime = latest.text(1);
        buffer.lastChatSequence = latest.integer(2);
        buffer.lastChatId = latest.text(3);
        break;
    }
}
void Storage::saveSettings(Settings &settings) {
    impl->requireSafeConfig();
    validate(settings);
    KeyringOperation keyring{impl->credentialStop};
    PasswordWrites passwords(keyring);
    atomicWrite(impl->config / "settings.toml", formatted(settingsDocument(settings, passwords)),
                impl->configDirectorySyncPending);
    passwords.commit();
}
void Storage::saveProfiles(Model &model) {
    impl->requireSafeConfig();
    validateProfiles(model);
    KeyringOperation keyring{impl->credentialStop};
    PasswordWrites passwords(keyring);
    atomicWrite(impl->config / "config.toml", formatted(profileDocument(model, passwords)),
                impl->configDirectorySyncPending);
    passwords.commit();
}
void Storage::save(Model &model) {
    impl->requireSafeConfig();
    validate(model.settings);
    if (!model.firstRun)
        validateProfiles(model);
    KeyringOperation keyring{impl->credentialStop};
    PasswordWrites uploadPasswords(keyring), profilePasswords(keyring);
    const string preferences = formatted(settingsDocument(model.settings, uploadPasswords));
    // Cancelling the wizard must not turn default profiles into saved connections.
    if (!model.firstRun) {
        const string profiles = formatted(profileDocument(model, profilePasswords));
        atomicWrite(impl->config / "config.toml", profiles, impl->configDirectorySyncPending);
        profilePasswords.commit();
    }
    atomicWrite(impl->config / "settings.toml", preferences, impl->configDirectorySyncPending);
    uploadPasswords.commit();
    model.credentialMigrationError.clear();
    Transaction transaction(impl->db);
    for (const auto &[id, buffer] : model.buffers) {
        if (buffer.kind == "mentions" || buffer.kind == "search" || buffer.kind == "summary")
            continue;
        impl->writeBuffer(buffer);
        Statement reopen(impl->db, "DELETE FROM closed_buffers WHERE id=?");
        reopen.bind(1, id);
        reopen.step();
    }
    // Preserve intentional closes separately from crash-orphaned message buffers.
    vector<string> removed;
    {
        Statement query(impl->db,
                        "SELECT id FROM (SELECT id FROM buffers UNION SELECT buffer AS id FROM "
                        "messages UNION SELECT buffer AS id FROM queued_sends) WHERE id NOT IN "
                        "(SELECT id FROM closed_buffers)");
        while (query.step())
            if (!model.buffers.contains(query.text(0)))
                removed.push_back(query.text(0));
    }
    for (const auto &id : removed)
        impl->closeBuffer(id);
    {
        Statement active(impl->db, "INSERT INTO meta(key,value) VALUES('active_buffer',?) ON "
                                   "CONFLICT(key) DO UPDATE SET value=excluded.value");
        active.bind(1, model.activeBuffer);
        active.step();
    }
    impl->retentionDays = model.settings.retentionDays;
    impl->maxMessages = model.settings.maxMessages;
    impl->trim();
    transaction.commit();
}
void Storage::queueSend(const Buffer &buffer, const string &label, const string &text) {
    if (buffer.id.empty() || label.empty())
        fail("cannot queue a send without a buffer ID and submission label");
    Transaction transaction(impl->db);
    impl->writeBuffer(buffer);
    Statement reopen(impl->db, "DELETE FROM closed_buffers WHERE id=?");
    reopen.bind(1, buffer.id);
    reopen.step();
    Statement write(impl->db, "INSERT INTO queued_sends(buffer,label,text) VALUES(?,?,?) "
                              "ON CONFLICT(buffer,label) DO UPDATE SET text=excluded.text");
    write.bind(1, buffer.id);
    write.bind(2, label);
    write.bind(3, text);
    write.step();
    transaction.commit();
}
void Storage::beginOutboxSend(const Buffer &buffer, Message &message) {
    Transaction transaction(impl->db);
    impl->persist(buffer.id, message, {}, 0, false, &buffer, &message.storageSequence,
                  &message.historyOrder, &message.orderingTimestamp);
    impl->retireSend(buffer.id, message.label);
    transaction.commit();
}
void Storage::storeOutboxParts(const Buffer &buffer, std::span<Message *const> parts) {
    Transaction transaction(impl->db);
    for (auto *part : parts)
        impl->persist(buffer.id, *part, {}, 0, false, &buffer, &part->storageSequence,
                      &part->historyOrder, &part->orderingTimestamp);
    transaction.commit();
}
void Storage::restoreOutboxSend(const Buffer &buffer, const string &label, const string &text) {
    Transaction transaction(impl->db);
    queueSend(buffer, label, text);
    impl->removeSendGhosts(buffer.id, label);
    transaction.commit();
}
void Storage::recoverSend(const Buffer &buffer, const string &label) {
    if (buffer.id.empty() || label.empty())
        fail("cannot recover a send without a buffer ID and submission label");
    Transaction transaction(impl->db);
    impl->writeBuffer(buffer);
    impl->removeSendGhosts(buffer.id, label);
    impl->retireSend(buffer.id, label);
    transaction.commit();
}
void Storage::closeBuffer(const Buffer &buffer, const vector<string> &submissions) {
    if (buffer.id.empty())
        fail("cannot close a buffer without a buffer ID");
    Transaction transaction(impl->db);
    impl->writeBuffer(buffer);
    impl->closeBuffer(buffer.id, submissions);
    transaction.commit();
}
bool Storage::append(const string &buffer, const Message &message, const string &completedSend,
                     size_t completedParts, bool confirmed, const Buffer *source,
                     int64_t *storedSequence, int64_t *storedOrder, int64_t *storedSortTime) {
    return impl->persist(buffer, message, completedSend, completedParts, confirmed, source,
                         storedSequence, storedOrder, storedSortTime);
}
bool Storage::update(const string &buffer, const Message &message, const string &completedSend,
                     size_t completedParts, bool confirmed, const Buffer *source,
                     int64_t *storedSequence, int64_t *storedOrder, int64_t *storedSortTime) {
    return impl->persist(buffer, message, completedSend, completedParts, confirmed, source,
                         storedSequence, storedOrder, storedSortTime);
}
bool Storage::ownReplyTarget(const string &buffer, const string &id) {
    Statement query(impl->db, "SELECT 1 FROM messages WHERE buffer=? AND id=? AND own=1 "
                              "AND pending=0 AND deleted=0 AND presence=0 AND local_echo=0");
    query.bind(1, buffer);
    query.bind(2, id);
    return query.step();
}
std::optional<Message> Storage::message(const string &buffer, const string &id) {
    if (id.empty())
        return {};
    Statement query(impl->db, "SELECT seq,COALESCE(id,'local:' || "
                              "seq),nick,text,time,reply,label,timestamp,own,pending,deleted,"
                              "mention,action,presence,local_echo,activity,activity_target,sort_"
                              "time,tie_order,mention_nick,preview_origin FROM messages WHERE "
                              "buffer=? AND id=?");
    query.bind(1, buffer);
    query.bind(2, id);
    if (query.step())
        return storedMessage(impl->db, query);
    if (const auto local = localSequence(id)) {
        Statement anonymous(impl->db,
                            "SELECT seq,COALESCE(id,'local:' || "
                            "seq),nick,text,time,reply,label,timestamp,own,pending,deleted,mention,"
                            "action,presence,local_echo,activity,activity_target,sort_time,tie_"
                            "order,mention_nick,preview_origin FROM messages "
                            "WHERE seq=? AND buffer=? "
                            "AND id IS NULL");
        anonymous.bind(1, *local);
        anonymous.bind(2, buffer);
        if (anonymous.step())
            return storedMessage(impl->db, anonymous);
    }
    return {};
}
std::optional<Message> Storage::historyReplay(const string &buffer, const Message &message) {
    if (message.pending || message.deleted || message.presence ||
        message.activity != ActivityKind::None || message.timestamp <= 0)
        return {};
    const auto time = irc::parseTimestampParts(message.time);
    if (!time || time->seconds != message.timestamp)
        return {};
    Statement query(
        impl->db,
        "SELECT seq,id,nick,text,time,reply,label,timestamp,own,pending,deleted,mention,"
        "action,presence,local_echo,activity,activity_target,sort_time,tie_order,"
        "mention_nick,preview_origin FROM messages WHERE seq=(SELECT CASE WHEN COUNT(*)=1 THEN "
        "MIN(seq) END FROM (SELECT seq FROM messages WHERE buffer=? AND sort_time=? "
        "AND time=? AND nick=? AND text=? AND reply=? AND own=? AND action=? "
        "AND timestamp=sort_time AND pending=0 AND deleted=0 AND presence=0 AND "
        "local_echo=0 AND activity=0 AND id<>'' AND "
        "(own=1 OR substr(id,1,6) NOT IN ('local:','local-')) LIMIT 2))");
    query.bind(1, buffer);
    query.bind(2, time->seconds);
    query.bind(3, message.time);
    query.bind(4, message.nick);
    query.bind(5, message.text);
    query.bind(6, message.reply);
    query.bind(7, static_cast<int64_t>(message.own));
    query.bind(8, static_cast<int64_t>(message.action));
    if (query.step())
        return storedMessage(impl->db, query);
    return {};
}
std::optional<std::pair<int64_t, int64_t>> Storage::messagePosition(const string &buffer,
                                                                    const string &id) {
    Statement query(impl->db, "SELECT seq,tie_order FROM messages WHERE buffer=? AND id=?");
    query.bind(1, buffer);
    query.bind(2, id);
    if (query.step())
        return std::pair{query.integer(0), query.integer(1)};
    if (const auto local = localSequence(id)) {
        Statement anonymous(impl->db, "SELECT seq,tie_order FROM messages "
                                      "WHERE buffer=? AND seq=? AND id IS NULL");
        anonymous.bind(1, buffer);
        anonymous.bind(2, *local);
        if (anonymous.step())
            return std::pair{anonymous.integer(0), anonymous.integer(1)};
    }
    return {};
}
std::optional<Storage::ReadPosition> Storage::readPosition(const string &buffer,
                                                           std::string_view marker) {
    if (marker.empty())
        return {};
    auto rowPosition = [&](std::string_view id) -> std::optional<ReadPosition> {
        Statement row(impl->db,
                      "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                      "WHERE buffer=? AND id=?");
        row.bind(1, buffer);
        row.bind(2, id);
        if (row.step())
            return storedReadPosition(row);
        if (const auto local = localSequence(id)) {
            Statement anonymous(
                impl->db, "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                          "WHERE seq=? AND buffer=? AND id IS NULL");
            anonymous.bind(1, *local);
            anonymous.bind(2, buffer);
            if (anonymous.step())
                return storedReadPosition(anonymous);
        }
        return {};
    };
    if (const auto position = rowPosition(marker))
        return position;
    if (marker.starts_with("local:"))
        if (const auto position = rowPosition(marker.substr(6)))
            return position;
    return timestampReadPosition(marker);
}
std::optional<Storage::ReadBoundary> Storage::latestReadBoundary(const string &buffer) {
    Statement row(
        impl->db,
        "SELECT sort_time,server_nanoseconds(time),tie_order,seq,COALESCE(id,'local:' || seq),time "
        "FROM messages WHERE buffer=? AND presence=0 AND pending=0 AND NOT(own=1 AND local_echo=1) "
        "ORDER BY sort_time DESC,server_nanoseconds(time) DESC,tie_order DESC,seq DESC LIMIT 1");
    row.bind(1, buffer);
    if (!row.step())
        return {};
    if (const auto position = timestampReadPosition(row.textView(5));
        position && std::get<0>(*position) == row.integer(0))
        return ReadBoundary{*position, row.text(5)};
    return ReadBoundary{storedReadPosition(row), "local:" + row.text(4)};
}
std::optional<HistoryCursor> Storage::latestHistoryBoundary(const string &buffer) {
    return latestStoredHistoryBoundary(impl->db, buffer);
}
void Storage::eraseMessage(const string &buffer, const string &id) {
    if (id.empty())
        return;
    Statement remove(impl->db, "DELETE FROM messages WHERE buffer=? AND id=?");
    remove.bind(1, buffer);
    remove.bind(2, id);
    remove.step();
    if (sqlite3_changes(impl->db) == 0)
        if (const auto local = localSequence(id)) {
            Statement anonymous(impl->db,
                                "DELETE FROM messages WHERE seq=? AND buffer=? AND id IS NULL");
            anonymous.bind(1, *local);
            anonymous.bind(2, buffer);
            anonymous.step();
        }
}
string Storage::renameBuffer(const string &oldId, const string &newId) {
    if (oldId.empty() || newId.empty())
        fail("cannot rename an empty buffer ID");
    if (oldId == newId)
        return {};
    Transaction transaction(impl->db);
    Buffer oldHistory, mergedHistory;
    oldHistory.id = oldId;
    mergedHistory.id = newId;
    loadHistoryState(oldHistory);
    loadHistoryState(mergedHistory);
    const auto oldDiscarded = historyDiscarded(oldId);
    const auto newDiscarded = historyDiscarded(newId);
    bool keepClosed = false;
    {
        Statement closed(impl->db, "SELECT EXISTS(SELECT 1 FROM closed_buffers WHERE id=?1) AND "
                                   "NOT EXISTS(SELECT 1 FROM buffers WHERE id=?2 AND NOT EXISTS "
                                   "(SELECT 1 FROM closed_buffers WHERE id=?2))");
        closed.bind(1, oldId);
        closed.bind(2, newId);
        if (closed.step())
            keepClosed = closed.integer(0) != 0;
    }
    auto before = [](const HistoryCursor &a, const HistoryCursor &b) {
        const auto at = irc::parseTimestampParts(a.time), bt = irc::parseTimestampParts(b.time);
        return at && bt &&
               std::pair(at->seconds, at->nanoseconds) < std::pair(bt->seconds, bt->nanoseconds);
    };
    auto sameTime = [&](const HistoryCursor &a, const HistoryCursor &b) {
        return irc::parseTimestampParts(a.time) && irc::parseTimestampParts(b.time) &&
               !before(a, b) && !before(b, a);
    };
    auto sameId = [](const HistoryCursor &a, const HistoryCursor &b) {
        return !a.id.empty() && a.id == b.id;
    };
    auto &source = oldHistory.historyState;
    auto &destination = mergedHistory.historyState;
    const bool sourcePrecedes = sameId(source.newest, destination.oldest);
    const bool sourceFollows = sameId(source.oldest, destination.newest);
    const bool sharedOldest = sameId(source.oldest, destination.oldest);
    const bool sharedNewest = sameId(source.newest, destination.newest);
    const bool sameOldest = sharedOldest || source.oldest == destination.oldest;
    bool overlap = sourcePrecedes || sourceFollows || sharedOldest || sharedNewest;
    if (!overlap) {
        Statement shared(impl->db, "SELECT 1 FROM messages AS s JOIN messages AS d "
                                   "ON d.buffer=? AND d.id=s.id WHERE s.buffer=? "
                                   "AND s.id<>'' AND s.local_echo=0 AND d.local_echo=0 LIMIT 1");
        shared.bind(1, newId);
        shared.bind(2, oldId);
        overlap = shared.step();
    }
    if (!overlap) {
        if (before(source.newest, destination.oldest) ||
            sameTime(source.newest, destination.oldest))
            destination.gaps.push_back({0, source.newest, destination.oldest, false});
        else if (before(destination.newest, source.oldest) ||
                 sameTime(destination.newest, source.oldest))
            destination.gaps.push_back({0, destination.newest, source.oldest, false});
    }
    const auto hasCursor = [](const HistoryCursor &cursor) {
        return !cursor.id.empty() || !cursor.time.empty();
    };
    if (hasCursor(source.oldest) &&
        (!hasCursor(destination.oldest) || (sourcePrecedes && !sameOldest) ||
         (sharedOldest && destination.oldest.time.empty() && !source.oldest.time.empty()) ||
         before(source.oldest, destination.oldest))) {
        destination.oldest = source.oldest;
        if (!sameOldest)
            destination.beginning = source.beginning;
    }
    if (sameOldest)
        destination.beginning = destination.beginning || source.beginning;
    if (hasCursor(source.newest) &&
        (!hasCursor(destination.newest) || (sourceFollows && !sharedNewest) ||
         (sharedNewest && destination.newest.time.empty() && !source.newest.time.empty()) ||
         before(destination.newest, source.newest)))
        destination.newest = source.newest;
    {
        Statement move(impl->db, "UPDATE history_gaps SET buffer=? WHERE buffer=?");
        move.bind(1, newId);
        move.bind(2, oldId);
        move.step();
    }
    destination.gaps.insert(destination.gaps.end(), source.gaps.begin(), source.gaps.end());
    saveHistoryState(mergedHistory);
    {
        Statement remove(impl->db, "DELETE FROM history_state WHERE buffer=?");
        remove.bind(1, oldId);
        remove.step();
    }
    string marker;
    std::optional<ReadPosition> markerPosition;
    {
        Statement markers(
            impl->db, "SELECT id,read_marker FROM buffers WHERE id IN (?,?) ORDER BY (id=?) DESC");
        markers.bind(1, oldId);
        markers.bind(2, newId);
        markers.bind(3, newId);
        while (markers.step()) {
            const auto candidate = markers.textView(1);
            if (candidate.empty())
                continue;
            const auto position = readPosition(markers.text(0), candidate);
            if (marker.empty() || (position && (!markerPosition || *position > *markerPosition))) {
                marker = candidate;
                markerPosition = position;
            }
        }
    }
    // Keep one row per server ID, with permanent redactions and the union of reactions.
    {
        Statement merge(
            impl->db,
            "UPDATE messages AS d SET "
            "nick=COALESCE(NULLIF(d.nick,''),s.nick),"
            "text=CASE WHEN d.deleted OR s.deleted THEN '' ELSE COALESCE(NULLIF(d.text,''),s.text) "
            "END,"
            "time=COALESCE(NULLIF(d.time,''),s.time),reply=COALESCE(NULLIF(d.reply,''),s.reply),"
            "label=COALESCE(NULLIF(d.label,''),s.label),"
            "timestamp=CASE WHEN d.timestamp=0 THEN s.timestamp ELSE d.timestamp END,"
            "sort_time=CASE WHEN d.timestamp=0 AND s.timestamp<>0 THEN s.sort_time ELSE "
            "d.sort_time END,"
            "tie_order=CASE WHEN d.timestamp=0 AND s.timestamp<>0 THEN s.tie_order ELSE "
            "d.tie_order END,tie_order_confirmed=MAX(d.tie_order_confirmed,s.tie_order_confirmed),"
            "received_at=MIN(d.received_at,s.received_at),own=MAX(d.own,s.own),pending=MIN(d."
            "pending,s.pending),"
            "deleted=MAX(d.deleted,s.deleted),mention=MAX(d.mention,s.mention),"
            "mention_nick=COALESCE(NULLIF(d.mention_nick,''),s.mention_nick),"
            "preview_origin=MAX(d.preview_origin,s.preview_origin),"
            "action=MAX(d.action,s.action),presence=MAX(d.presence,s.presence),"
            "local_echo=CASE WHEN d.local_echo=0 OR s.local_echo=0 THEN 0 "
            "WHEN d.local_echo=2 OR s.local_echo=2 THEN 2 ELSE 1 END,"
            "activity_target=CASE WHEN d.activity=0 THEN s.activity_target ELSE d.activity_target "
            "END,"
            "activity=CASE WHEN d.activity=0 THEN s.activity ELSE d.activity END "
            "FROM messages AS s WHERE s.buffer=? AND d.buffer=? AND s.id IS NOT NULL AND "
            "d.id=s.id");
        merge.bind(1, oldId);
        merge.bind(2, newId);
        merge.step();
    }
    {
        Statement reactions(
            impl->db,
            "INSERT OR IGNORE INTO reactions(message,emoji,nick,ordinal) "
            "SELECT d.seq,r.emoji,r.nick,r.ordinal FROM reactions AS r "
            "JOIN messages AS s ON s.seq=r.message JOIN messages AS d ON d.id=s.id AND d.buffer=? "
            "WHERE s.buffer=? AND d.deleted=0");
        reactions.bind(1, newId);
        reactions.bind(2, oldId);
        reactions.step();
    }
    for (const char *sql : {
             "INSERT INTO bookmarks SELECT d.seq,k.saved_at FROM bookmarks k "
             "JOIN messages s ON s.seq=k.message JOIN messages d ON d.id=s.id AND d.buffer=? "
             "WHERE s.buffer=? AND d.deleted=0 ON CONFLICT(message) DO UPDATE SET "
             "saved_at=MAX(saved_at,excluded.saved_at)",
             "UPDATE OR IGNORE reaction_events AS r SET message=d.seq FROM messages s "
             "JOIN messages d ON d.id=s.id AND d.buffer=? "
             "WHERE s.seq=r.message AND s.buffer=? AND d.deleted=0",
             "INSERT INTO reaction_activity SELECT d.seq,r.emoji,r.actor_key,r.actor,r.active,"
             "r.event_at,r.event_time,r.event_seq,r.added_at,r.added_time,r.added_seq FROM reaction_activity r "
             "JOIN messages s ON s.seq=r.message JOIN messages d ON d.id=s.id AND d.buffer=? "
             "WHERE s.buffer=? AND d.deleted=0 ON CONFLICT(message,emoji,actor_key) DO UPDATE SET "
             "actor=excluded.actor,active=excluded.active,event_at=excluded.event_at,"
             "event_time=excluded.event_time,event_seq=excluded.event_seq,added_at=excluded.added_at,"
             "added_time=excluded.added_time,added_seq=excluded.added_seq "
             "WHERE (excluded.event_at,server_nanoseconds(excluded.event_time),excluded.event_seq) > "
             "(event_at,server_nanoseconds(event_time),event_seq)"}) {
        Statement merge(impl->db, sql);
        merge.bind(1, newId);
        merge.bind(2, oldId);
        merge.step();
    }
    {
        Statement duplicates(impl->db,
                             "DELETE FROM messages WHERE buffer=? AND id IS NOT NULL AND EXISTS "
                             "(SELECT 1 FROM messages AS d WHERE d.buffer=? AND d.id=messages.id)");
        duplicates.bind(1, oldId);
        duplicates.bind(2, newId);
        duplicates.step();
        Statement move(impl->db, "UPDATE messages SET buffer=? WHERE buffer=?");
        move.bind(1, newId);
        move.bind(2, oldId);
        move.step();
        Statement redacted(impl->db, "DELETE FROM reactions WHERE message IN (SELECT seq FROM "
                                     "messages WHERE buffer=? AND deleted=1)");
        redacted.bind(1, newId);
        redacted.step();
    }
    {
        Statement move(impl->db, "UPDATE queued_sends SET buffer=? WHERE buffer=?");
        move.bind(1, newId);
        move.bind(2, oldId);
        move.step();
    }
    const auto slash = newId.find('/');
    const string server = slash == string::npos ? string{} : newId.substr(0, slash);
    const string target = slash == string::npos ? newId : newId.substr(slash + 1);
    const string kind =
        target == "*server*"
            ? "server"
            : (!target.empty() && (target[0] == '#' || target[0] == '&') ? "channel" : "query");
    {
        Statement merge(
            impl->db,
            "INSERT INTO "
            "buffers(id,server,target,title,kind,draft,topic,read_marker,unread,muted,archived) "
            "SELECT ?,?,?,CASE WHEN title='' OR title=target THEN ? ELSE title "
            "END,kind,draft,topic,read_marker,unread,muted,archived FROM buffers WHERE id=? "
            "ON CONFLICT(id) DO UPDATE SET "
            "draft=CASE WHEN buffers.draft='' THEN excluded.draft WHEN excluded.draft='' OR "
            "buffers.draft=excluded.draft THEN buffers.draft ELSE buffers.draft || char(10) || "
            "excluded.draft END,"
            "topic=COALESCE(NULLIF(buffers.topic,''),excluded.topic),unread=MIN(2147483647,buffers."
            "unread+excluded.unread),muted=COALESCE(NULLIF(buffers.muted,0),excluded.muted),"
            "archived=(buffers.archived AND excluded.archived)");
        merge.bind(1, newId);
        merge.bind(2, server);
        merge.bind(3, target);
        merge.bind(4, target);
        merge.bind(5, oldId);
        merge.step();
        Statement create(
            impl->db,
            "INSERT OR IGNORE INTO buffers(id,server,target,title,kind) VALUES(?,?,?,?,?)");
        create.bind(1, newId);
        create.bind(2, server);
        create.bind(3, target);
        create.bind(4, target);
        create.bind(5, kind);
        create.step();
        Statement name(impl->db, "UPDATE buffers SET server=?,target=?,title=CASE WHEN title='' OR "
                                 "title=target THEN ? ELSE title END,read_marker=? WHERE id=?");
        name.bind(1, server);
        name.bind(2, target);
        name.bind(3, target);
        name.bind(4, marker);
        name.bind(5, newId);
        name.step();
        Statement remove(impl->db, "DELETE FROM buffers WHERE id=?");
        remove.bind(1, oldId);
        remove.step();
        Statement reopen(impl->db, "DELETE FROM closed_buffers WHERE id IN (?,?)");
        reopen.bind(1, oldId);
        reopen.bind(2, newId);
        reopen.step();
        if (keepClosed) {
            Statement close(impl->db, "INSERT INTO closed_buffers(id,discarded_at) VALUES(?,?)");
            close.bind(1, newId);
            close.bind(2, std::max(oldDiscarded.value_or(""), newDiscarded.value_or("")));
            close.step();
        }
        Statement active(impl->db, "UPDATE meta SET value=? WHERE key='active_buffer' AND value=?");
        active.bind(1, newId);
        active.bind(2, oldId);
        active.step();
    }
    // Resolve an ID marker again after duplicate rows have been consolidated.
    if (const auto position = readPosition(newId, marker)) {
        Statement unread(impl->db,
                         "UPDATE buffers SET unread=(SELECT COUNT(*) FROM messages WHERE buffer=? "
                         "AND (sort_time,server_nanoseconds(time),tie_order,seq)>(?,?,?,?) "
                         "AND own=0 AND presence=0) WHERE id=?");
        unread.bind(1, newId);
        unread.bind(2, std::get<0>(*position));
        unread.bind(3, std::get<1>(*position));
        unread.bind(4, std::get<2>(*position));
        unread.bind(5, std::get<3>(*position));
        unread.bind(6, newId);
        unread.step();
    } else {
        Statement unread(impl->db, "UPDATE buffers SET unread=MIN(unread,(SELECT COUNT(*) FROM "
                                   "messages WHERE buffer=? AND own=0 AND presence=0)) WHERE id=?");
        unread.bind(1, newId);
        unread.bind(2, newId);
        unread.step();
    }
    transaction.commit();
    impl->mentionScans.erase(oldId);
    impl->mentionScans.erase(newId);
    return marker;
}
vector<Message> Storage::history(const string &buffer, int limit, const string &before,
                                 const HistoryAnchor *retained) {
    if (limit == 0 || limit < -1)
        return {};
    if (limit > 0)
        limit = std::min(limit, impl->maxMessages);
    bool contentOnly = false;
    if (limit > 0) {
        Statement source(impl->db, "SELECT kind,target FROM buffers WHERE id=?");
        source.bind(1, buffer);
        if (source.step() && (source.text(0) == "channel" || source.text(0) == "query") &&
            source.text(1) != "*server*")
            contentOnly = true;
    }
    int64_t beforeTime = std::numeric_limits<int64_t>::max(),
            beforeSequence = std::numeric_limits<int64_t>::max();
    int64_t beforeOrder = std::numeric_limits<int64_t>::max();
    int64_t beforeNanoseconds = std::numeric_limits<int64_t>::max();
    if (!before.empty()) {
        bool found = false;
        // Opaque stored IDs take precedence even when they look like timestamps/local IDs.
        Statement cursor(impl->db,
                         "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                         "WHERE buffer=? AND id=?");
        cursor.bind(1, buffer);
        cursor.bind(2, before);
        if (cursor.step()) {
            beforeTime = cursor.integer(0);
            beforeNanoseconds = cursor.integer(1);
            beforeOrder = cursor.integer(2);
            beforeSequence = cursor.integer(3);
            found = true;
        } else if (retained && retained->buffer == buffer && retained->id == before &&
                   retained->sequence > 0 && retained->tieOrder >= 0) {
            Statement row(impl->db,
                          "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                          "WHERE buffer=? AND seq=?");
            row.bind(1, buffer);
            row.bind(2, retained->sequence);
            if (row.step()) {
                beforeTime = row.integer(0);
                beforeNanoseconds = row.integer(1);
                beforeOrder = row.integer(2);
                beforeSequence = row.integer(3);
            } else {
                beforeTime = retained->sortTime;
                beforeNanoseconds = retained->nanoseconds;
                beforeOrder = retained->tieOrder;
                beforeSequence = retained->sequence;
            }
            found = true;
        } else {
            // Raw times retain their stored seconds/sequence boundary, even for legacy
            // rows whose sort_time differs from the timestamp's parsed seconds.
            Statement rawTime(
                impl->db, "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                          "WHERE buffer=? AND time=? "
                          "ORDER BY sort_time,server_nanoseconds(time),tie_order,seq LIMIT 1");
            rawTime.bind(1, buffer);
            rawTime.bind(2, before);
            if (rawTime.step()) {
                beforeTime = rawTime.integer(0);
                beforeNanoseconds = rawTime.integer(1);
                beforeOrder = rawTime.integer(2);
                beforeSequence = rawTime.integer(3);
                found = true;
            }
            // The old local-sequence/raw-time OR selected the earlier matching tuple.
            // Reject noncanonical leading zeroes, which never matched 'local:' || seq.
            if (const auto local = localSequence(before); local && before[6] != '0') {
                Statement row(
                    impl->db,
                    "SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
                    "WHERE buffer=? AND seq=?");
                row.bind(1, buffer);
                row.bind(2, *local);
                if (row.step()) {
                    const auto position =
                        std::tuple{row.integer(0), row.integer(1), row.integer(2), row.integer(3)};
                    if (!found || position < std::tie(beforeTime, beforeNanoseconds, beforeOrder,
                                                      beforeSequence)) {
                        std::tie(beforeTime, beforeNanoseconds, beforeOrder, beforeSequence) =
                            position;
                        found = true;
                    }
                }
            }
        }
        if (!found) {
            const auto timestamp = irc::parseTimestampParts(before);
            if (!timestamp)
                fail("history cursor '" + before + "' was not found in buffer '" + buffer + "'");
            beforeTime = timestamp->seconds;
            beforeNanoseconds = timestamp->nanoseconds;
            beforeOrder = 0;
            beforeSequence = 0;
        }
    }
    // SQLite cannot seek every component of a row-value bound containing an expression.
    // Each disjoint tuple range contributes at most limit rows to this bounded merge.
    Statement query(impl->db,
                    "SELECT seq,COALESCE(id,'local:' || "
                    "seq),nick,text,time,reply,label,timestamp,own,pending,deleted,"
                    "mention,action,presence,local_echo,activity,activity_target,sort_time,"
                    "tie_order,mention_nick,preview_origin FROM messages WHERE seq IN "
                    "(SELECT seq FROM (SELECT seq FROM messages WHERE buffer=?1 "
                    "AND (?7=0 OR (presence=0 AND NOT(own=1 AND local_echo=1))) AND "
                    "sort_time=?2 AND server_nanoseconds(time)=?3 AND tie_order=?4 "
                    "AND seq<?5 ORDER BY seq DESC LIMIT ?6) UNION ALL "
                    "SELECT seq FROM (SELECT seq FROM messages WHERE buffer=?1 "
                    "AND (?7=0 OR (presence=0 AND NOT(own=1 AND local_echo=1))) AND "
                    "sort_time=?2 AND server_nanoseconds(time)=?3 AND tie_order<?4 "
                    "ORDER BY tie_order DESC,seq DESC LIMIT ?6) UNION ALL "
                    "SELECT seq FROM (SELECT seq FROM messages WHERE buffer=?1 "
                    "AND (?7=0 OR (presence=0 AND NOT(own=1 AND local_echo=1))) AND "
                    "sort_time=?2 AND server_nanoseconds(time)<?3 ORDER BY "
                    "server_nanoseconds(time) DESC,tie_order DESC,seq DESC LIMIT ?6) UNION ALL "
                    "SELECT seq FROM (SELECT seq FROM messages WHERE buffer=?1 "
                    "AND (?7=0 OR (presence=0 AND NOT(own=1 AND local_echo=1))) AND "
                    "sort_time<?2 ORDER BY sort_time DESC,server_nanoseconds(time) DESC,"
                    "tie_order DESC,seq DESC LIMIT ?6)) ORDER BY sort_time DESC,"
                    "server_nanoseconds(time) DESC,tie_order DESC,seq DESC LIMIT ?6");
    query.bind(1, buffer);
    query.bind(2, beforeTime);
    query.bind(3, beforeNanoseconds);
    query.bind(4, beforeOrder);
    query.bind(5, beforeSequence);
    query.bind(6, static_cast<int64_t>(limit));
    query.bind(7, static_cast<int64_t>(contentOnly));
    vector<Message> messages;
    while (query.step())
        messages.push_back(storedMessage(impl->db, query));
    std::reverse(messages.begin(), messages.end());
    return messages;
}
vector<Message> Storage::historyAround(const string &buffer, const Message &anchor) {
    if (!anchor.storageSequence)
        return {};
    auto rows = history(buffer, 100, anchor.id);
    Statement query(
        impl->db,
        "SELECT seq,COALESCE(id,'local:' || seq),nick,text,time,reply,label,timestamp,"
        "own,pending,deleted,mention,action,presence,local_echo,activity,activity_target,"
        "sort_time,tie_order,mention_nick,preview_origin FROM messages WHERE buffer=? AND "
        "presence=0 "
        "AND (sort_time,server_nanoseconds(time),tie_order,seq) > "
        "(SELECT sort_time,server_nanoseconds(time),tie_order,seq FROM messages "
        "WHERE seq=?) ORDER BY sort_time,server_nanoseconds(time),tie_order,seq LIMIT 100");
    query.bind(1, buffer);
    query.bind(2, anchor.storageSequence);
    while (query.step())
        rows.push_back(storedMessage(impl->db, query));
    return rows;
}
void Storage::visitChatSummaryRows(const string &buffer,
                                   const std::function<bool(const ChatSummaryRow &)> &visit) {
    // Use the history index in reverse, without opening reaction queries or materializing pages.
    Statement query(
        impl->db,
        "SELECT sort_time,server_nanoseconds(time),tie_order,seq,COALESCE(id,'local:' || seq),"
        "nick,text,own,action FROM messages WHERE buffer=? AND presence=0 AND deleted=0 "
        "AND pending=0 AND local_echo<>1 AND nick<>'' AND text<>'' "
        "ORDER BY sort_time DESC,server_nanoseconds(time) DESC,tie_order DESC,seq DESC");
    query.bind(1, buffer);
    while (query.step())
        if (!visit({storedReadPosition(query), query.textView(4), query.textView(5),
                    query.textView(6), query.integer(7) != 0, query.integer(8) != 0}))
            break;
}
void Storage::visitRecentSpeakers(const string &buffer, int limit,
                                  const std::function<void(std::string_view, int64_t)> &visit) {
    // Match the bounded history window before discarding rows that cannot seed SMART.
    Statement query(
        impl->db,
        "SELECT nick,timestamp FROM ("
        "SELECT nick,timestamp,presence,deleted FROM messages WHERE buffer=?1 "
        "AND ((presence=0 AND NOT(own=1 AND local_echo=1)) OR NOT EXISTS ("
        "SELECT 1 FROM buffers WHERE id=?1 AND kind IN ('channel','query') AND target<>'*server*')) "
        "ORDER BY sort_time DESC,server_nanoseconds(time) DESC,tie_order DESC,seq DESC LIMIT ?2) "
        "WHERE presence=0 AND deleted=0 AND timestamp>0 AND nick<>''");
    query.bind(1, buffer);
    query.bind(2, static_cast<int64_t>(std::min(limit, impl->maxMessages)));
    while (query.step())
        visit(query.textView(0), query.integer(1));
}
void Storage::read(const string &buffer, const string &marker, int unread) {
    Statement write(
        impl->db,
        "INSERT INTO buffers(id,server,target,title,kind,read_marker,unread) VALUES(?,?,?,?,?,?,?) "
        "ON CONFLICT(id) DO UPDATE SET read_marker=excluded.read_marker,unread=excluded.unread");
    const auto slash = buffer.find('/');
    const string target = slash == string::npos ? string{} : buffer.substr(slash + 1);
    write.bind(1, buffer);
    write.bind(2, slash == string::npos ? string{} : buffer.substr(0, slash));
    write.bind(3, target);
    write.bind(4, target);
    write.bind(5, target == "*server*" ? string("server") : string("channel"));
    write.bind(6, marker);
    write.bind(7, static_cast<int64_t>(unread));
    write.step();
}
void Storage::clearHistory() {
    Transaction transaction(impl->db);
    execute(impl->db, "DELETE FROM messages; DELETE FROM history_state; DELETE FROM history_gaps;"
                      "DELETE FROM history_discovery; DELETE FROM chat_summaries;"
                      "UPDATE buffers SET unread=0,read_marker='';");
    transaction.commit();
    // Checkpoint deletion without blocking other connections' read transactions.
    if (sqlite3_get_autocommit(impl->db))
        checkpoint(impl->db, SQLITE_CHECKPOINT_PASSIVE, "checkpoint cleared history");
}
void Storage::clearHistory(const string &buffer) {
    Transaction transaction(impl->db);
    for (const auto *table : {"history_state", "history_gaps"}) {
        const string sql = string("DELETE FROM ") + table + " WHERE buffer=?";
        Statement remove(impl->db, sql.c_str());
        remove.bind(1, buffer);
        remove.step();
    }
    {
        Statement remove(impl->db, "DELETE FROM messages WHERE buffer=?");
        remove.bind(1, buffer);
        remove.step();
    }
    {
        Statement reset(impl->db, "UPDATE buffers SET unread=0,read_marker='' WHERE id=?");
        reset.bind(1, buffer);
        reset.step();
    }
    transaction.commit();
}
void Storage::preflightLocalReset() {
    if (!sqlite3_get_autocommit(impl->db))
        fail("cannot clear local data during an active database write");
    const auto &config = impl->config;
    const int directory = ::open(config.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory >= 0) {
        closeChecked(directory, config);
        return;
    }
    const int error = errno;
    std::error_code ignored;
    if (fs::is_symlink(fs::symlink_status(config, ignored)))
        fail("reset cannot safely remove transport policies through a symlinked configuration "
             "directory");
    if (error == ENOENT)
        return; // An already absent configuration directory needs no cleanup.
    errno = error;
    systemFail("open configuration directory for reset", config);
}
void Storage::clearLocalData(LocalData scope) {
    if (scope == LocalData::Connections) {
        removeConfigFile(impl->config / "config.toml");
        return;
    }
    auto *db = impl->db;
    const bool reset = scope == LocalData::All;
    if (reset)
        preflightLocalReset();
    else if (!sqlite3_get_autocommit(db))
        fail("cannot clear local data during an active database write");
    try {
        Transaction transaction(db);
        switch (scope) {
        case LocalData::ChatHistory:
        case LocalData::ServerLogs: {
            const bool logs = scope == LocalData::ServerLogs;
            // Closed buffers retain their kind. Only orphan rows use the entire target
            // after the first slash to identify the reserved server buffer.
            const auto clear = [&](const char *statement, const char *column,
                                   const char *condition = "") {
                string sql(statement);
                sql += logs ? " WHERE COALESCE(" : " WHERE NOT COALESCE(";
                sql += "(SELECT kind='server' FROM buffers AS source WHERE source.id=";
                sql += column;
                sql += "),substr(";
                sql += column;
                sql += ",instr(";
                sql += column;
                sql += ",'/'))='/*server*')";
                sql += condition;
                execute(db, sql.c_str());
            };
            // Unconfirmed own echoes can be the only copy left for failed-send recovery.
            clear("DELETE FROM messages", "messages.buffer",
                  logs ? "" : " AND NOT (own=1 AND local_echo=1)");
            execute(db, logs ? "UPDATE buffers SET unread=0,read_marker='' WHERE kind='server'"
                             : "UPDATE buffers SET unread=0,read_marker='' WHERE kind<>'server'");
            if (!logs) {
                clear("DELETE FROM history_state", "history_state.buffer");
                clear("DELETE FROM history_gaps", "history_gaps.buffer");
                execute(db, "DELETE FROM history_discovery; DELETE FROM chat_summaries;");
            }
            break;
        }
        case LocalData::Drafts:
            // Provisional own echoes can also restore failed-send text without a queue backup.
            // Keep successful writes without echo acknowledgment (local_echo=2).
            execute(db, "UPDATE buffers SET draft='' WHERE draft<>'';"
                        "DELETE FROM queued_sends;"
                        "DELETE FROM messages WHERE own=1 AND local_echo=1;");
            break;
        case LocalData::All:
            // Reactions cascade from messages. Keep the schema and the open connection.
            execute(db, "DELETE FROM messages; DELETE FROM history_state; DELETE FROM history_gaps;"
                        "DELETE FROM history_discovery; DELETE FROM queued_sends;"
                        "DELETE FROM buffers; DELETE FROM closed_buffers; DELETE FROM meta;"
                        "DELETE FROM nick_notes; DELETE FROM chat_summaries;"
                        "DELETE FROM sqlite_sequence;");
            break;
        case LocalData::Connections: // Handled before opening the database transaction.
        case LocalData::Preferences:
        case LocalData::Cache:
            fail("this data scope is not managed by SQLite");
        }
        transaction.commit();
    } catch (const std::runtime_error &error) {
        if (reset)
            fail(
                "reset could not clear the local database; configuration files were not touched: " +
                string(error.what()));
        throw;
    }
    if (scope == LocalData::ChatHistory || reset)
        impl->mentionScans.clear();
    if (!reset)
        return;
    impl->historyInvalidations.clear();
    const Settings defaults;
    impl->retentionDays = defaults.retentionDays;
    impl->maxMessages = defaults.maxMessages;

    const char *phase = "the database checkpoint";
    try {
        checkpoint(db, SQLITE_CHECKPOINT_TRUNCATE, "truncate the reset database WAL");
        phase = "STS policies";
        irc::clearSts(impl->config);
        phase = "preferences";
        removeConfigFile(impl->config / "settings.toml");
        // Remove the first-run sentinel last so a partial reset can be retried.
        phase = "connection profiles";
        removeConfigFile(impl->config / "config.toml");
    } catch (const std::runtime_error &error) {
        fail("reset stopped at " + string(phase) +
             "; the local database was cleared"
             " and earlier steps were not undone: " +
             error.what());
    }
    impl->configSafe = true;
}
void Storage::prune(const Settings &settings) {
    validate(settings);
    Transaction transaction(impl->db);
    impl->retentionDays = settings.retentionDays;
    impl->maxMessages = settings.maxMessages;
    impl->trim();
    transaction.commit();
}
} // namespace blast
