#define _POSIX_C_SOURCE 200809L

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <poll.h>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {
volatile std::sig_atomic_t g_interrupted = 0;

void handle_sigint(int) noexcept {
    g_interrupted = 1;
}

#define APP_NAME "lamepaste"
#define APP_VERSION "2.0.6"
constexpr int DEFAULT_HISTORY_LIMIT = 20;
constexpr int MAX_HISTORY_LIMIT = 100000;
constexpr std::size_t IO_CHUNK_SIZE = 64 * 1024;
constexpr std::size_t PREVIEW_BYTES = 72;
constexpr int DEFAULT_CLIPBOARD_TIMEOUT_SECONDS = 30;
constexpr int MAX_CLIPBOARD_TIMEOUT_SECONDS = 600;
constexpr int MAX_INPUT_TIMEOUT_SECONDS = 86400;
constexpr int SQLITE_ROW_HEADROOM = 64 * 1024;

struct Fd {
    int value{-1};
    Fd() = default;
    explicit Fd(int fd) : value(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value(other.value) { other.value = -1; }
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) { reset(); value = other.value; other.value = -1; }
        return *this;
    }
    void reset(int fd = -1) noexcept {
        if (value >= 0) { const int old = value; value = -1; (void)::close(old); }
        value = fd;
    }
    int get() const noexcept { return value; }
};

struct DbDeleter { void operator()(sqlite3* db) const noexcept { if (db) sqlite3_close(db); } };
using DbPtr = std::unique_ptr<sqlite3, DbDeleter>;
struct StmtDeleter { void operator()(sqlite3_stmt* st) const noexcept { if (st) sqlite3_finalize(st); } };
using StmtPtr = std::unique_ptr<sqlite3_stmt, StmtDeleter>;
struct BlobDeleter { void operator()(sqlite3_blob* blob) const noexcept { if (blob) sqlite3_blob_close(blob); } };
using BlobPtr = std::unique_ptr<sqlite3_blob, BlobDeleter>;

class TempFile {
public:
    TempFile() = default;
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    int fd() const noexcept { return fd_.get(); }

    bool create(std::string& error) {
        const char* env = std::getenv("TMPDIR");
        std::string base = (env && *env) ? env : "/tmp";
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        std::string pattern = base + "/lamepaste.XXXXXX";
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        int raw = ::mkstemp(writable.data());
        if (raw < 0 && base != "/tmp") {
            pattern = "/tmp/lamepaste.XXXXXX";
            writable.assign(pattern.begin(), pattern.end());
            writable.push_back('\0');
            raw = ::mkstemp(writable.data());
        }
        if (raw < 0) {
            error = "cannot create secure temporary file: " + std::string(std::strerror(errno));
            return false;
        }
        fd_.reset(raw);
        (void)::unlink(writable.data()); // Keep the file private and automatically remove it.
        if (::fchmod(fd_.get(), S_IRUSR | S_IWUSR) != 0) {
            error = "cannot secure temporary file: " + std::string(std::strerror(errno));
            fd_.reset();
            return false;
        }
        const int flags = ::fcntl(fd_.get(), F_GETFD);
        if (flags < 0 || ::fcntl(fd_.get(), F_SETFD, flags | FD_CLOEXEC) < 0) {
            error = "cannot configure temporary file: " + std::string(std::strerror(errno));
            fd_.reset();
            return false;
        }
        return true;
    }
private:
    Fd fd_;
};

enum class Action { Pipe, History, Show, Restore, Help, Version };

struct Options {
    Action action{Action::Pipe};
    bool action_seen{false};
    bool no_clipboard{false};
    bool null_mode{false};
    const char* db_path{nullptr};
    int history_limit{DEFAULT_HISTORY_LIMIT};
    sqlite3_int64 clip_id{0};
    int clipboard_timeout{DEFAULT_CLIPBOARD_TIMEOUT_SECONDS};
    int input_idle_timeout{0}; // Zero means no idle timeout; normal pipe EOF ends input.
};

void print_usage(FILE* out) {
    std::fprintf(out,
        "Usage:\n"
        "  command | " APP_NAME " [--db PATH] [--no-clipboard] [--input-timeout SEC]\n"
        "  command | " APP_NAME " --null [--input-timeout SEC]\n"
        "  " APP_NAME " [--db PATH] --history [N]\n"
        "  " APP_NAME " [--db PATH] --show ID\n"
        "  " APP_NAME " [--db PATH] --restore ID [--no-clipboard]\n"
        "\n"
        "Normal pipe mode saves the exact bytes from standard input to a private SQLite history database.\n"
        "Input is spooled to a private temporary file so large input is not held in RAM.\n"
        "Clipboard copying is attempted after the history entry has been committed.\n"
        "Use --null to consume and discard piped input without opening SQLite or using the clipboard.\n"
        "When stderr is a terminal, --null shows the Lamer rotating spinner and live byte/throughput status.\n"
        "\n"
        "Options:\n"
        "  -d, --db PATH             Use a different SQLite database file\n"
        "      --no-clipboard        Save/restore without using the desktop clipboard\n"
        "  -H, --history [N]         List newest N entries (default: %d; max: %d)\n"
        "      --show ID             Write original bytes directly to stdout\n"
        "      --restore ID          Re-save an entry and copy it to the clipboard\n"
        "      --clipboard-timeout N Stop waiting for clipboard utility after N sec (1-%d)\n"
        "      --input-timeout N     Abort if stdin is idle for N sec (1-%d)\n"
        "      --null                Consume/discard input; show spinner; skip SQLite and clipboard\n"
        "  -h, --help                Show this help\n"
        "      --version             Show version\n"
        "\n"
        "Database: ~/.local/share/lamepaste/lamepaste.db\n"
        "Override with LAMEPASTE_DB or --db PATH. The database is not encrypted.\n"
        "Input size is bounded by the connected SQLite library's configured BLOB limit.\n",
        DEFAULT_HISTORY_LIMIT, MAX_HISTORY_LIMIT, MAX_CLIPBOARD_TIMEOUT_SECONDS,
        MAX_INPUT_TIMEOUT_SECONDS);
}

bool parse_unsigned(std::string_view s, uint64_t& out) {
    if (s.empty() || s.front() == '-' || s.front() == '+') return false;
    uint64_t value = 0;
    const char* first = s.data();
    const char* last = first + s.size();
    auto result = std::from_chars(first, last, value, 10);
    if (result.ec != std::errc{} || result.ptr != last) return false;
    out = value;
    return true;
}

bool parse_positive_id(const char* s, sqlite3_int64& out) {
    if (!s) return false;
    uint64_t value = 0;
    if (!parse_unsigned(s, value) || value == 0 || value > static_cast<uint64_t>(std::numeric_limits<sqlite3_int64>::max())) return false;
    out = static_cast<sqlite3_int64>(value);
    return true;
}

bool parse_bounded_int(const char* s, int min_value, int max_value, int& out) {
    if (!s) return false;
    uint64_t value = 0;
    if (!parse_unsigned(s, value) || value < static_cast<uint64_t>(min_value) || value > static_cast<uint64_t>(max_value)) return false;
    out = static_cast<int>(value);
    return true;
}

bool parse_options(int argc, char** argv, Options& opt, int& exit_code) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0) {
            opt.action = Action::Help;
            opt.action_seen = true;
        } else if (std::strcmp(arg, "--version") == 0) {
            opt.action = Action::Version;
            opt.action_seen = true;
        } else if (std::strcmp(arg, "-d") == 0 || std::strcmp(arg, "--db") == 0) {
            if (i + 1 >= argc || argv[i + 1][0] == '\0') {
                std::fprintf(stderr, APP_NAME ": --db requires a non-empty path\n"); exit_code = 2; return false;
            }
            opt.db_path = argv[++i];
        } else if (std::strcmp(arg, "--no-clipboard") == 0) {
            opt.no_clipboard = true;
        } else if (std::strcmp(arg, "--null") == 0) {
            opt.null_mode = true;
        } else if (std::strcmp(arg, "--clipboard-timeout") == 0) {
            if (i + 1 >= argc || !parse_bounded_int(argv[++i], 1, MAX_CLIPBOARD_TIMEOUT_SECONDS, opt.clipboard_timeout)) {
                std::fprintf(stderr, APP_NAME ": --clipboard-timeout requires seconds between 1 and %d\n", MAX_CLIPBOARD_TIMEOUT_SECONDS); exit_code = 2; return false;
            }
        } else if (std::strcmp(arg, "--input-timeout") == 0) {
            if (i + 1 >= argc || !parse_bounded_int(argv[++i], 1, MAX_INPUT_TIMEOUT_SECONDS, opt.input_idle_timeout)) {
                std::fprintf(stderr, APP_NAME ": --input-timeout requires seconds between 1 and %d\n", MAX_INPUT_TIMEOUT_SECONDS); exit_code = 2; return false;
            }
        } else if (std::strcmp(arg, "-H") == 0 || std::strcmp(arg, "--history") == 0) {
            if (opt.action_seen) {
                std::fprintf(stderr, APP_NAME ": specify only one action\n"); exit_code = 2; return false;
            }
            opt.action = Action::History;
            opt.action_seen = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                if (!parse_bounded_int(argv[i + 1], 1, MAX_HISTORY_LIMIT, opt.history_limit)) {
                    std::fprintf(stderr, APP_NAME ": history limit must be between 1 and %d\n", MAX_HISTORY_LIMIT); exit_code = 2; return false;
                }
                ++i;
            }
        } else if (std::strcmp(arg, "--show") == 0 || std::strcmp(arg, "--restore") == 0) {
            if (opt.action_seen || i + 1 >= argc) {
                std::fprintf(stderr, APP_NAME ": %s requires one positive ID; only one action may be used\n", arg); exit_code = 2; return false;
            }
            opt.action = std::strcmp(arg, "--show") == 0 ? Action::Show : Action::Restore;
            opt.action_seen = true;
            if (!parse_positive_id(argv[++i], opt.clip_id)) {
                std::fprintf(stderr, APP_NAME ": ID must be a positive integer\n"); exit_code = 2; return false;
            }
        } else {
            std::fprintf(stderr, APP_NAME ": unknown option or argument: %s\n", arg);
            print_usage(stderr);
            exit_code = 2;
            return false;
        }
    }
    return true;
}

std::string default_database_path() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) {
        passwd* pw = ::getpwuid(::getuid());
        if (pw && pw->pw_dir && *pw->pw_dir) home = pw->pw_dir;
    }
    if (!home || !*home) return {};
    return std::string(home) + "/.local/share/lamepaste/lamepaste.db";
}

bool ensure_parent_directory(const std::string& db_path, std::string& error) {
    if (db_path == ":memory:") return true;
    const fs::path parent = fs::path(db_path).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        error = "cannot create database directory '" + parent.string() + "': " + ec.message();
        return false;
    }
    struct stat st{};
    if (::stat(parent.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        error = "database parent is not a directory: " + parent.string();
        return false;
    }
    return true;
}

bool reject_unsafe_database_path(const std::string& path, std::string& error) {
    if (path == ":memory:") return true;
    struct stat st{};
    if (::lstat(path.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            error = "refusing to open a symbolic link as the database: " + path;
            return false;
        }
        if (!S_ISREG(st.st_mode)) {
            error = "database path exists but is not a regular file: " + path;
            return false;
        }
    } else if (errno != ENOENT) {
        error = "cannot inspect database path '" + path + "': " + std::strerror(errno);
        return false;
    }
    return true;
}

bool exec_sql(sqlite3* db, const char* sql, std::string& error) {
    char* detail = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &detail);
    if (rc != SQLITE_OK) {
        error = detail ? detail : sqlite3_errmsg(db);
        sqlite3_free(detail);
        return false;
    }
    return true;
}

bool open_database(const std::string& path, DbPtr& db, std::string& error) {
    if (!ensure_parent_directory(path, error) || !reject_unsafe_database_path(path, error)) return false;
    sqlite3* raw = nullptr;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    int rc = sqlite3_open_v2(path.c_str(), &raw, flags, nullptr);
    if (rc != SQLITE_OK) {
        error = "cannot open database '" + path + "': " + (raw ? sqlite3_errmsg(raw) : "out of memory");
        if (raw) sqlite3_close(raw);
        return false;
    }
    db.reset(raw);
    (void)sqlite3_busy_timeout(db.get(), 5000);
    if (path != ":memory:" && ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0) {
        error = "cannot restrict database permissions for '" + path + "': " + std::strerror(errno);
        db.reset();
        return false;
    }
    if (!exec_sql(db.get(),
        "PRAGMA trusted_schema=OFF;"
        "CREATE TABLE IF NOT EXISTS clips ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " copied_at TEXT NOT NULL,"
        " byte_count INTEGER NOT NULL CHECK(byte_count >= 0),"
        " payload BLOB NOT NULL"
        ");"
        "CREATE INDEX IF NOT EXISTS clips_copied_at_idx ON clips(copied_at);"
        "PRAGMA user_version=1;", error)) {
        db.reset();
        return false;
    }
    return true;
}

uint64_t max_safe_payload_size(sqlite3* db) {
    const int raw_limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, -1);
    if (raw_limit <= SQLITE_ROW_HEADROOM) return 0;
    const uint64_t limit = static_cast<uint64_t>(raw_limit - SQLITE_ROW_HEADROOM);
    return std::min<uint64_t>(limit, static_cast<uint64_t>(std::numeric_limits<int>::max()));
}

bool make_timestamp(char* out, std::size_t out_size) {
    const std::time_t now = std::time(nullptr);
    if (now == static_cast<std::time_t>(-1)) return false;
    struct tm local{};
    if (!::localtime_r(&now, &local)) return false;
    return ::strftime(out, out_size, "%Y-%m-%d %H:%M:%S %z", &local) != 0;
}

bool write_all(int fd, const unsigned char* data, std::size_t size, std::string& error) {
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = ::write(fd, data + offset, size - offset);
        if (n > 0) { offset += static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        error = n == 0 ? "write returned zero bytes" : std::strerror(errno);
        return false;
    }
    return true;
}

bool pread_exact_or_eof(int fd, unsigned char* data, std::size_t want, std::size_t& got,
                        uint64_t offset, std::string& error) {
    got = 0;
    while (got < want) {
        if (offset + got > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
            error = "temporary file offset exceeds this platform's limit";
            return false;
        }
        const ssize_t n = ::pread(fd, data + got, want - got, static_cast<off_t>(offset + got));
        if (n > 0) { got += static_cast<std::size_t>(n); continue; }
        if (n == 0) return true;
        if (errno == EINTR) continue;
        error = std::strerror(errno);
        return false;
    }
    return true;
}

bool read_stdin_to_temp(int fd, TempFile& temp, int idle_timeout, uint64_t max_bytes,
                        uint64_t& total, bool& interrupted, std::string& error) {
    std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
    total = 0;
    interrupted = false;
    for (;;) {
        if (g_interrupted) {
            interrupted = true;
            return true;
        }
        if (idle_timeout > 0) {
            struct pollfd pfd{fd, POLLIN, 0};
            int rc;
            do { rc = ::poll(&pfd, 1, idle_timeout * 1000); }
            while (rc < 0 && errno == EINTR && !g_interrupted);
            if (g_interrupted) {
                interrupted = true;
                return true;
            }
            if (rc == 0) { error = "standard input was idle for " + std::to_string(idle_timeout) + " seconds; aborted by --input-timeout"; return false; }
            if (rc < 0) { error = "waiting for standard input failed: " + std::string(std::strerror(errno)); return false; }
        }
        const ssize_t n = ::read(fd, chunk.data(), chunk.size());
        if (n == 0) return true;
        if (n < 0) {
            if (errno == EINTR && g_interrupted) {
                interrupted = true;
                return true;
            }
            if (errno == EINTR) continue;
            error = "reading standard input failed: " + std::string(std::strerror(errno));
            return false;
        }
        const uint64_t got = static_cast<uint64_t>(n);
        if (got > max_bytes - std::min(max_bytes, total)) {
            error = "input exceeds the safe SQLite payload limit of " + std::to_string(max_bytes) + " bytes; no history entry was written";
            return false;
        }
        if (!write_all(temp.fd(), chunk.data(), static_cast<std::size_t>(n), error)) {
            error = "writing temporary input failed: " + error;
            return false;
        }
        total += got;
    }
}

std::string format_byte_count(double bytes) {
    static constexpr const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    std::size_t unit = 0;
    while (bytes >= 1024.0 && unit + 1 < (sizeof(units) / sizeof(units[0]))) {
        bytes /= 1024.0;
        ++unit;
    }
    char text[64]{};
    if (unit == 0) std::snprintf(text, sizeof(text), "%.0f %s", bytes, units[unit]);
    else std::snprintf(text, sizeof(text), "%.1f %s", bytes, units[unit]);
    return text;
}

// Use the established Lamer rotating Braille spinner for --null. A pipe has
// no generally available total length, so percentage/ETA would be fabricated;
// the spinner signals activity while bytes and throughput report real progress.
class NullProgressBar {
public:
    NullProgressBar() : enabled_(::isatty(STDERR_FILENO) != 0), started_(Clock::now()) {}

    void update(uint64_t total, bool force = false) {
        if (!enabled_) return;
        const auto now = Clock::now();
        if (!force && last_update_ != Clock::time_point{} &&
            now - last_update_ < std::chrono::milliseconds(100)) return;
        last_update_ = now;

        static constexpr std::array<const char*, 10> frames = {
            "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
        };
        const char* term = std::getenv("TERM");
        const bool color = std::getenv("NO_COLOR") == nullptr &&
                           (!term || std::strcmp(term, "dumb") != 0);
        const char* cyan_on = color ? "\033[1;96m" : "";
        const char* color_off = color ? "\033[0m" : "";
        const char* frame = frames[frame_index_ % frames.size()];
        ++frame_index_;

        const double elapsed = std::max(0.001, std::chrono::duration<double>(now - started_).count());
        const std::string amount = format_byte_count(static_cast<double>(total));
        const std::string rate = format_byte_count(static_cast<double>(total) / elapsed);
        std::fprintf(stderr, "\r\033[2K%s%s%s NULL | %s | %s/s | %.1fs",
                     cyan_on, frame, color_off, amount.c_str(), rate.c_str(), elapsed);
        std::fflush(stderr);
    }

    void clear() {
        if (!enabled_) return;
        std::fputs("\r\033[2K", stderr);
        std::fflush(stderr);
        enabled_ = false;
    }

private:
    bool enabled_{false};
    Clock::time_point started_{};
    Clock::time_point last_update_{};
    std::size_t frame_index_{0};
};

bool discard_stdin(int fd, int idle_timeout, uint64_t& total,
                   bool& interrupted, std::string& error, NullProgressBar& progress) {
    std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
    total = 0;
    interrupted = false;
    auto last_input = Clock::now();
    progress.update(total);
    for (;;) {
        if (g_interrupted) {
            interrupted = true;
            progress.update(total, true);
            return true;
        }

        int poll_timeout_ms = 100; // Also drives the rotating spinner.
        if (idle_timeout > 0) {
            const auto idle_deadline = last_input + std::chrono::seconds(idle_timeout);
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(idle_deadline - Clock::now()).count();
            if (remaining <= 0) {
                error = "standard input was idle for " + std::to_string(idle_timeout) + " seconds; aborted by --input-timeout";
                return false;
            }
            poll_timeout_ms = static_cast<int>(std::min<int64_t>(poll_timeout_ms, remaining));
        }

        struct pollfd pfd{fd, POLLIN, 0};
        int rc;
        do { rc = ::poll(&pfd, 1, poll_timeout_ms); }
        while (rc < 0 && errno == EINTR && !g_interrupted);
        if (g_interrupted) {
            interrupted = true;
            progress.update(total, true);
            return true;
        }
        if (rc == 0) {
            progress.update(total);
            continue;
        }
        if (rc < 0) {
            error = "waiting for standard input failed: " + std::string(std::strerror(errno));
            return false;
        }

        const ssize_t n = ::read(fd, chunk.data(), chunk.size());
        if (n == 0) {
            progress.update(total, true);
            return true;
        }
        if (n < 0) {
            if (errno == EINTR && g_interrupted) {
                interrupted = true;
                progress.update(total, true);
                return true;
            }
            if (errno == EINTR) continue;
            error = "reading standard input failed: " + std::string(std::strerror(errno));
            return false;
        }
        const uint64_t got = static_cast<uint64_t>(n);
        if (got > std::numeric_limits<uint64_t>::max() - total) {
            error = "input byte counter overflowed";
            return false;
        }
        total += got;
        last_input = Clock::now();
        progress.update(total);
    }
}

bool copy_blob_to_temp(sqlite3* db, sqlite3_int64 id, TempFile& temp,
                       uint64_t max_bytes, uint64_t& total, std::string& error) {
    sqlite3_blob* raw_blob = nullptr;
    int rc = sqlite3_blob_open(db, "main", "clips", "payload", id, 0, &raw_blob);
    if (rc != SQLITE_OK) { error = "cannot open history payload: " + std::string(sqlite3_errmsg(db)); return false; }
    BlobPtr blob(raw_blob);
    const int nbytes = sqlite3_blob_bytes(blob.get());
    if (nbytes < 0 || static_cast<uint64_t>(nbytes) > max_bytes) {
        error = "history payload exceeds the safe SQLite payload limit";
        return false;
    }
    std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
    uint64_t offset = 0;
    while (offset < static_cast<uint64_t>(nbytes)) {
        const int amount = static_cast<int>(std::min<uint64_t>(chunk.size(), static_cast<uint64_t>(nbytes) - offset));
        rc = sqlite3_blob_read(blob.get(), chunk.data(), amount, static_cast<int>(offset));
        if (rc != SQLITE_OK) { error = "cannot read history payload: " + std::string(sqlite3_errmsg(db)); return false; }
        if (!write_all(temp.fd(), chunk.data(), static_cast<std::size_t>(amount), error)) {
            error = "writing temporary restore file failed: " + error;
            return false;
        }
        offset += static_cast<uint64_t>(amount);
    }
    total = static_cast<uint64_t>(nbytes);
    return true;
}

bool lookup_byte_count(sqlite3* db, sqlite3_int64 id, uint64_t& count, std::string& error) {
    sqlite3_stmt* raw = nullptr;
    int rc = sqlite3_prepare_v2(db, "SELECT byte_count FROM clips WHERE id=?1", -1, &raw, nullptr);
    if (rc != SQLITE_OK) { error = "cannot prepare history lookup: " + std::string(sqlite3_errmsg(db)); return false; }
    StmtPtr stmt(raw);
    sqlite3_bind_int64(stmt.get(), 1, id);
    rc = sqlite3_step(stmt.get());
    if (rc == SQLITE_DONE) { error = "no history entry with ID " + std::to_string(id); return false; }
    if (rc != SQLITE_ROW) { error = "cannot read history metadata: " + std::string(sqlite3_errmsg(db)); return false; }
    const sqlite3_int64 raw_count = sqlite3_column_int64(stmt.get(), 0);
    if (raw_count < 0) { error = "invalid byte count in history database"; return false; }
    count = static_cast<uint64_t>(raw_count);
    return true;
}

bool spool_database_blob(sqlite3* db, sqlite3_int64 id, TempFile& temp,
                         uint64_t max_bytes, uint64_t& total, std::string& error) {
    uint64_t expected = 0;
    if (!lookup_byte_count(db, id, expected, error)) return false;
    if (expected > max_bytes) { error = "history entry exceeds the safe SQLite payload limit"; return false; }
    if (!copy_blob_to_temp(db, id, temp, max_bytes, total, error)) return false;
    if (total != expected) {
        error = "history database integrity mismatch: byte_count does not match payload length";
        return false;
    }
    return true;
}

bool insert_spooled_entry(sqlite3* db, int source_fd, uint64_t size,
                          sqlite3_int64& new_id, std::string& error) {
    if (size > static_cast<uint64_t>(std::numeric_limits<int>::max()) || size > static_cast<uint64_t>(std::numeric_limits<sqlite3_int64>::max())) {
        error = "input is too large for this SQLite incremental-BLOB interface";
        return false;
    }
    char timestamp[64]{};
    if (!make_timestamp(timestamp, sizeof(timestamp))) { error = "could not generate a local date/time stamp"; return false; }

    if (!exec_sql(db, "BEGIN IMMEDIATE", error)) return false;
    bool committed = false;
    auto rollback = [&]() { if (!committed) { std::string ignored; (void)exec_sql(db, "ROLLBACK", ignored); } };

    sqlite3_stmt* raw_stmt = nullptr;
    const int prepare_rc = sqlite3_prepare_v2(db,
        "INSERT INTO clips(copied_at, byte_count, payload) VALUES(?1, ?2, zeroblob(?2))",
        -1, &raw_stmt, nullptr);
    if (prepare_rc != SQLITE_OK) {
        error = "cannot prepare history insert: " + std::string(sqlite3_errmsg(db)); rollback(); return false;
    }
    StmtPtr stmt(raw_stmt);
    int rc = sqlite3_bind_text(stmt.get(), 1, timestamp, -1, SQLITE_TRANSIENT);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(size));
    if (rc != SQLITE_OK) {
        error = "cannot bind history metadata: " + std::string(sqlite3_errmsg(db)); stmt.reset(); rollback(); return false;
    }
    rc = sqlite3_step(stmt.get());
    if (rc != SQLITE_DONE) {
        error = "cannot create history entry: " + std::string(sqlite3_errmsg(db)); stmt.reset(); rollback(); return false;
    }
    new_id = sqlite3_last_insert_rowid(db);
    stmt.reset();

    if (size > 0) {
        sqlite3_blob* raw_blob = nullptr;
        rc = sqlite3_blob_open(db, "main", "clips", "payload", new_id, 1, &raw_blob);
        if (rc != SQLITE_OK) { error = "cannot open new history payload: " + std::string(sqlite3_errmsg(db)); rollback(); return false; }
        BlobPtr blob(raw_blob);
        std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
        uint64_t offset = 0;
        while (offset < size) {
            const int amount = static_cast<int>(std::min<uint64_t>(chunk.size(), size - offset));
            std::size_t got = 0;
            if (!pread_exact_or_eof(source_fd, chunk.data(), static_cast<std::size_t>(amount), got, offset, error)) {
                error = "cannot read temporary input: " + error; blob.reset(); rollback(); return false;
            }
            if (got != static_cast<std::size_t>(amount)) {
                error = "temporary input ended unexpectedly; history transaction cancelled"; blob.reset(); rollback(); return false;
            }
            rc = sqlite3_blob_write(blob.get(), chunk.data(), amount, static_cast<int>(offset));
            if (rc != SQLITE_OK) { error = "cannot write history payload: " + std::string(sqlite3_errmsg(db)); blob.reset(); rollback(); return false; }
            offset += static_cast<uint64_t>(amount);
        }
        blob.reset();
    }
    if (!exec_sql(db, "COMMIT", error)) { rollback(); return false; }
    committed = true;
    return true;
}

bool command_exists(const std::string& command) {
    if (command.find('/') != std::string::npos) return ::access(command.c_str(), X_OK) == 0;
    const char* path_env = std::getenv("PATH");
    if (!path_env) return false;
    std::string path(path_env);
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(':', start);
        const std::string directory = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const std::string candidate = (directory.empty() ? "." : directory) + "/" + command;
        if (::access(candidate.c_str(), X_OK) == 0) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

int remaining_milliseconds(Clock::time_point deadline) {
    const auto now = Clock::now();
    if (now >= deadline) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (ms > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
    return static_cast<int>(std::max<int64_t>(1, ms));
}

bool wait_child_until(pid_t pid, Clock::time_point deadline, int& status, std::string& error) {
    for (;;) {
        const pid_t rc = ::waitpid(pid, &status, WNOHANG);
        if (rc == pid) return true;
        if (rc < 0) {
            if (errno == EINTR) continue;
            error = "waitpid failed: " + std::string(std::strerror(errno));
            return false;
        }
        if (Clock::now() >= deadline) {
            error = "clipboard utility timed out";
            return false;
        }
        struct timespec pause{0, 20 * 1000 * 1000};
        while (::nanosleep(&pause, &pause) != 0 && errno == EINTR) {}
    }
}

void kill_process_group(pid_t pid) {
    if (pid > 0) {
        (void)::kill(-pid, SIGKILL);
        (void)::kill(pid, SIGKILL);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
}

bool run_clipboard_command(const std::vector<std::string>& args, int source_fd, uint64_t size,
                           Clock::time_point deadline, std::string& error) {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) { error = "pipe failed: " + std::string(std::strerror(errno)); return false; }
    Fd read_end(fds[0]);
    Fd write_end(fds[1]);
    for (int fd : fds) {
        const int flags = ::fcntl(fd, F_GETFD);
        if (flags < 0 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
            error = "cannot configure clipboard pipe: " + std::string(std::strerror(errno)); return false;
        }
    }

    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) { error = "fork failed: " + std::string(std::strerror(errno)); return false; }
    if (pid == 0) {
        (void)::setpgid(0, 0);
        ::close(write_end.get());
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        (void)::sigaction(SIGPIPE, &sa, nullptr);
        if (::dup2(read_end.get(), STDIN_FILENO) < 0) _exit(126);
        ::close(read_end.get());
        ::execvp(argv[0], argv.data());
        _exit(errno == ENOENT ? 127 : 126);
    }
    (void)::setpgid(pid, pid);
    read_end.reset();
    const int old_flags = ::fcntl(write_end.get(), F_GETFL);
    if (old_flags < 0 || ::fcntl(write_end.get(), F_SETFL, old_flags | O_NONBLOCK) < 0) {
        error = "cannot make clipboard pipe non-blocking: " + std::string(std::strerror(errno));
        kill_process_group(pid);
        return false;
    }

    std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
    uint64_t offset = 0;
    while (offset < size) {
        const std::size_t amount = static_cast<std::size_t>(std::min<uint64_t>(chunk.size(), size - offset));
        std::size_t got = 0;
        if (!pread_exact_or_eof(source_fd, chunk.data(), amount, got, offset, error) || got != amount) {
            if (error.empty()) error = "temporary clipboard input ended unexpectedly";
            kill_process_group(pid);
            return false;
        }
        std::size_t sent = 0;
        while (sent < got) {
            const int wait_ms = remaining_milliseconds(deadline);
            if (wait_ms == 0) {
                error = "clipboard utility exceeded the configured timeout";
                kill_process_group(pid);
                return false;
            }
            struct pollfd pfd{write_end.get(), POLLOUT, 0};
            int poll_rc;
            do { poll_rc = ::poll(&pfd, 1, wait_ms); } while (poll_rc < 0 && errno == EINTR);
            if (poll_rc == 0) continue;
            if (poll_rc < 0) {
                error = "polling clipboard pipe failed: " + std::string(std::strerror(errno));
                kill_process_group(pid);
                return false;
            }
            const ssize_t n = ::write(write_end.get(), chunk.data() + sent, got - sent);
            if (n > 0) { sent += static_cast<std::size_t>(n); continue; }
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            error = n == 0 ? "clipboard pipe returned zero bytes" : "writing to clipboard utility failed: " + std::string(std::strerror(errno));
            kill_process_group(pid);
            return false;
        }
        offset += static_cast<uint64_t>(got);
    }
    write_end.reset();

    int status = 0;
    if (!wait_child_until(pid, deadline, status, error)) {
        kill_process_group(pid);
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (WIFSIGNALED(status)) error = args.front() + " terminated by signal " + std::to_string(WTERMSIG(status));
        else error = args.front() + " exited with status " + std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return false;
    }
    return true;
}

bool copy_to_clipboard(int source_fd, uint64_t size, int timeout_seconds, std::string& error) {
    const char* wayland_env = std::getenv("WAYLAND_DISPLAY");
    const char* x11_env = std::getenv("DISPLAY");
    const bool wayland = wayland_env && *wayland_env;
    const bool x11 = x11_env && *x11_env;
    const std::vector<std::vector<std::string>> candidates = {
        {"wl-copy"},
        {"xclip", "-selection", "clipboard", "-in"},
        {"xsel", "--clipboard", "--input"}
    };
    std::vector<std::size_t> order;
    auto add = [&](std::size_t idx) { if (std::find(order.begin(), order.end(), idx) == order.end()) order.push_back(idx); };
    if (wayland) add(0);
    if (x11) { add(1); add(2); }
    // Mixed / nested sessions: last-chance attempts, just as the original version did.
    add(0); add(1); add(2);

    bool found = false;
    std::string last_error = "no supported clipboard program found";
    const auto deadline = Clock::now() + std::chrono::seconds(timeout_seconds);
    for (const std::size_t idx : order) {
        if (Clock::now() >= deadline) {
            last_error = "clipboard helper attempts reached the overall " + std::to_string(timeout_seconds) + "-second timeout";
            break;
        }
        const auto& candidate = candidates[idx];
        if (!command_exists(candidate.front())) continue;
        found = true;
        if (run_clipboard_command(candidate, source_fd, size, deadline, last_error)) return true;
    }
    if (!found) error = "no clipboard utility found; install wl-clipboard (Wayland), xclip or xsel (X11)";
    else error = last_error;
    return false;
}

void print_preview(const unsigned char* data, std::size_t len) {
    const std::size_t limit = std::min(len, PREVIEW_BYTES);
    for (std::size_t i = 0; i < limit; ++i) {
        const unsigned char c = data[i];
        if (c == '\n') std::fputs("\\n", stdout);
        else if (c == '\r') std::fputs("\\r", stdout);
        else if (c == '\t') std::fputs("\\t", stdout);
        else if (c == '\0') std::fputs("\\0", stdout);
        else if (c == '\\') std::fputs("\\\\", stdout);
        else if (c >= 0x20 && c <= 0x7e) std::fputc(c, stdout);
        else std::printf("\\x%02x", static_cast<unsigned int>(c));
    }
    if (len > limit) std::fputs("...", stdout);
}

bool show_history(sqlite3* db, int limit, std::string& error) {
    sqlite3_stmt* raw = nullptr;
    const int rc = sqlite3_prepare_v2(db,
        "SELECT id, copied_at, byte_count, substr(payload,1,72) FROM clips ORDER BY id DESC LIMIT ?1",
        -1, &raw, nullptr);
    if (rc != SQLITE_OK) { error = "cannot query history: " + std::string(sqlite3_errmsg(db)); return false; }
    StmtPtr stmt(raw);
    if (sqlite3_bind_int(stmt.get(), 1, limit) != SQLITE_OK) { error = "cannot bind history limit: " + std::string(sqlite3_errmsg(db)); return false; }
    std::puts("ID\tDATE/TIME\tBYTES\tPREVIEW");
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        const sqlite3_int64 id = sqlite3_column_int64(stmt.get(), 0);
        const unsigned char* when = sqlite3_column_text(stmt.get(), 1);
        const sqlite3_int64 byte_count = sqlite3_column_int64(stmt.get(), 2);
        const auto* payload = static_cast<const unsigned char*>(sqlite3_column_blob(stmt.get(), 3));
        const int bytes = sqlite3_column_bytes(stmt.get(), 3);
        std::printf("%lld\t%s\t%lld\t", static_cast<long long>(id), when ? reinterpret_cast<const char*>(when) : "(unknown)", static_cast<long long>(byte_count));
        print_preview(payload, bytes > 0 ? static_cast<std::size_t>(bytes) : 0);
        std::fputc('\n', stdout);
        if (std::ferror(stdout)) { error = "writing history output failed"; return false; }
    }
    if (step_rc != SQLITE_DONE) { error = "history query failed: " + std::string(sqlite3_errmsg(db)); return false; }
    if (std::fflush(stdout) != 0) { error = "flushing history output failed: " + std::string(std::strerror(errno)); return false; }
    return true;
}

bool show_clip(sqlite3* db, sqlite3_int64 id, std::string& error) {
    uint64_t expected = 0;
    if (!lookup_byte_count(db, id, expected, error)) return false;
    sqlite3_blob* raw = nullptr;
    int rc = sqlite3_blob_open(db, "main", "clips", "payload", id, 0, &raw);
    if (rc != SQLITE_OK) { error = "cannot open history entry: " + std::string(sqlite3_errmsg(db)); return false; }
    BlobPtr blob(raw);
    const int blob_size = sqlite3_blob_bytes(blob.get());
    if (blob_size < 0 || static_cast<uint64_t>(blob_size) != expected) {
        error = "history database integrity mismatch: byte_count does not match payload length";
        return false;
    }
    std::array<unsigned char, IO_CHUNK_SIZE> chunk{};
    uint64_t offset = 0;
    while (offset < expected) {
        const int amount = static_cast<int>(std::min<uint64_t>(chunk.size(), expected - offset));
        rc = sqlite3_blob_read(blob.get(), chunk.data(), amount, static_cast<int>(offset));
        if (rc != SQLITE_OK) { error = "cannot read history entry: " + std::string(sqlite3_errmsg(db)); return false; }
        if (!write_all(STDOUT_FILENO, chunk.data(), static_cast<std::size_t>(amount), error)) {
            error = "writing entry to stdout failed: " + error;
            return false;
        }
        offset += static_cast<uint64_t>(amount);
    }
    return true;
}

int run(int argc, char** argv) {
    // Restrict newly created files and directories; existing directories are not chmodded.
    (void)::umask(0077);
    // Convert broken pipes into normal write errors instead of process termination.
    struct sigaction pipe_action{};
    pipe_action.sa_handler = SIG_IGN;
    sigemptyset(&pipe_action.sa_mask);
    (void)::sigaction(SIGPIPE, &pipe_action, nullptr);

    // Turn Ctrl+C into a request to finish the current capture safely instead of
    // terminating before the bytes already received can be committed.
    struct sigaction interrupt_action{};
    interrupt_action.sa_handler = handle_sigint;
    sigemptyset(&interrupt_action.sa_mask);
    interrupt_action.sa_flags = 0; // Deliberately do not use SA_RESTART.
    (void)::sigaction(SIGINT, &interrupt_action, nullptr);
    g_interrupted = 0;

    Options opt;
    int parse_exit_code = 2;
    if (!parse_options(argc, argv, opt, parse_exit_code)) return parse_exit_code;
    if (opt.action == Action::Help) { print_usage(stdout); return 0; }
    if (opt.action == Action::Version) { std::puts("lamepaste " APP_VERSION " (C++17)"); return 0; }

    if (opt.null_mode) {
        if (opt.action != Action::Pipe) {
            std::fprintf(stderr, APP_NAME ": --null can only be used with piped input, not with history/show/restore actions\n");
            return 2;
        }
        if (::isatty(STDIN_FILENO)) {
            std::fprintf(stderr, APP_NAME ": --null expects piped input; example: printf 'hello' | " APP_NAME " --null\n");
            return 2;
        }
        uint64_t discarded_bytes = 0;
        bool interrupted_during_input = false;
        std::string null_error;
        NullProgressBar progress;
        if (!discard_stdin(STDIN_FILENO, opt.input_idle_timeout, discarded_bytes,
                           interrupted_during_input, null_error, progress)) {
            progress.clear();
            std::fprintf(stderr, APP_NAME ": %s\n", null_error.c_str());
            return 1;
        }
        progress.clear();
        if (interrupted_during_input || g_interrupted) {
            std::fprintf(stderr, APP_NAME ": --null interrupted: consumed and discarded %llu bytes; database and clipboard untouched\n",
                static_cast<unsigned long long>(discarded_bytes));
            return 130;
        }
        std::fprintf(stderr, APP_NAME ": --null complete: consumed and discarded %llu bytes; database and clipboard untouched\n",
            static_cast<unsigned long long>(discarded_bytes));
        return 0;
    }

    std::string db_path;
    if (opt.db_path) db_path = opt.db_path;
    else if (const char* env_db = std::getenv("LAMEPASTE_DB"); env_db && *env_db) db_path = env_db;
    else db_path = default_database_path();
    if (db_path.empty()) {
        std::fprintf(stderr, APP_NAME ": cannot determine home directory; set HOME or use --db PATH\n");
        return 1;
    }

    std::string error;
    DbPtr db;
    if (!open_database(db_path, db, error)) {
        std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
        return 1;
    }
    const uint64_t max_bytes = max_safe_payload_size(db.get());
    if (max_bytes == 0) {
        std::fprintf(stderr, APP_NAME ": SQLite's configured payload limit is too small for safe operation\n");
        return 1;
    }

    if (opt.action == Action::History) {
        if (show_history(db.get(), opt.history_limit, error)) return 0;
        std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
        return 1;
    }
    if (opt.action == Action::Show) {
        if (show_clip(db.get(), opt.clip_id, error)) return 0;
        std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
        return 1;
    }

    TempFile temp;
    if (!temp.create(error)) {
        std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
        return 1;
    }
    uint64_t input_size = 0;
    bool interrupted_during_input = false;
    if (opt.action == Action::Pipe) {
        if (::isatty(STDIN_FILENO)) {
            std::fprintf(stderr, APP_NAME ": expected piped input; example: printf 'hello' | " APP_NAME "\n");
            return 2;
        }
        if (!read_stdin_to_temp(STDIN_FILENO, temp, opt.input_idle_timeout, max_bytes,
                                input_size, interrupted_during_input, error)) {
            std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
            return 1;
        }
        if (interrupted_during_input && input_size == 0) {
            std::fprintf(stderr, APP_NAME ": Ctrl+C received before any input was captured; nothing was saved\n");
            return 130;
        }
    } else if (opt.action == Action::Restore) {
        if (!spool_database_blob(db.get(), opt.clip_id, temp, max_bytes, input_size, error)) {
            std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
            return 1;
        }
    }

    sqlite3_int64 new_id = 0;
    if (!insert_spooled_entry(db.get(), temp.fd(), input_size, new_id, error)) {
        std::fprintf(stderr, APP_NAME ": %s\n", error.c_str());
        return 1;
    }

    if (opt.no_clipboard) {
        std::fprintf(stderr, APP_NAME ": saved entry #%lld (%llu bytes) to %s (clipboard skipped)%s\n",
            static_cast<long long>(new_id), static_cast<unsigned long long>(input_size), db_path.c_str(),
            (interrupted_during_input || g_interrupted) ? "; Ctrl+C received" : "");
        return (interrupted_during_input || g_interrupted) ? 130 : 0;
    }

    if (!copy_to_clipboard(temp.fd(), input_size, opt.clipboard_timeout, error)) {
        std::fprintf(stderr,
            APP_NAME ": saved entry #%lld (%llu bytes) to %s, but clipboard copy failed: %s\n",
            static_cast<long long>(new_id), static_cast<unsigned long long>(input_size), db_path.c_str(), error.c_str());
        return 1;
    }
    const bool interrupted = interrupted_during_input || g_interrupted;
    std::fprintf(stderr, APP_NAME ": saved entry #%lld (%llu bytes) to history and clipboard%s\n",
        static_cast<long long>(new_id), static_cast<unsigned long long>(input_size),
        interrupted ? " (Ctrl+C received; capture was completed safely)" : "");
    return interrupted ? 130 : 0;
}
} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::bad_alloc&) {
        std::fprintf(stderr, "lamepaste: out of memory; no uncaught exception escaped\n");
        return 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "lamepaste: unexpected error handled safely: %s\n", ex.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "lamepaste: unexpected non-standard error handled safely\n");
        return 1;
    }
}
