// Independent landscape (6x5) & portrait (4x6) home screen layout sidecar engine.
// Stores per-(mode, orient) screens and container=-100 item coordinates in
// /data/user_de/0/com.miui.home/files/kpad_orient_layouts.db, and swaps them
// transactionally into the active launcher SQLite DB on orientation change.

#include "split_layout.hpp"

#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr const char *kLogTag = "KPAD_HYOS";
constexpr const char *kSidecarDir = "/data/user_de/0/com.miui.home/files";
constexpr const char *kSidecarPath = "/data/user_de/0/com.miui.home/files/kpad_orient_layouts.db";

constexpr int kSqliteOk = 0;
constexpr int kSqliteRow = 100;
constexpr int kSqliteDone = 101;
constexpr int kSqliteNull = 5;
constexpr int kSqliteOpenRwMutex = 0x00010002;
constexpr int kSqliteOpenRwcMutex = 0x00010006;
constexpr int kSqliteCheckpointPassive = 0;
using SqliteDestructor = void (*)(void *);
const SqliteDestructor kSqliteTransient = reinterpret_cast<SqliteDestructor>(-1);

bool g_split_reset = false;

void slog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void slog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_write(ANDROID_LOG_INFO, kLogTag, buf);
}

struct SqliteApi {
    int (*open_v2)(const char *, void **, int, const char *);
    int (*exec)(void *, const char *, int (*)(void *, int, char **, char **), void *, char **);
    int (*prepare_v2)(void *, const char *, int, void **, const char **);
    int (*step)(void *);
    int (*finalize)(void *);
    int (*close_v2)(void *);
    int (*busy_timeout)(void *, int);
    int (*wal_checkpoint_v2)(void *, const char *, int, int *, int *);
    int (*bind_int64)(void *, int, int64_t);
    int (*bind_text)(void *, int, const char *, int, void (*)(void *));
    int (*bind_null)(void *, int);
    int64_t (*column_int64)(void *, int);
    const unsigned char *(*column_text)(void *, int);
    int (*column_type)(void *, int);
    const char *(*errmsg)(void *);
};

uint32_t elf_gnu_hash(const char *s) {
    uint32_t h = 5381u;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
        h = (h << 5) + h + *p;
    }
    return h;
}

uint32_t elf_sysv_hash(const char *s) {
    uint32_t h = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s); *p; ++p) {
        h = (h << 4) + *p;
        uint32_t g = h & 0xF0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

struct LoadedElfLookup {
    uintptr_t base = 0;
    const Elf64_Sym *symtab = nullptr;
    const char *strtab = nullptr;
    const uint32_t *gnu_hash = nullptr;
    const uint32_t *sysv_hash = nullptr;
    bool found = false;
};

int find_misqlite3_phdr_cb(struct dl_phdr_info *info, size_t, void *data) {
    if (!info || !info->dlpi_name) return 0;
    const char *slash = strrchr(info->dlpi_name, '/');
    const char *base_name = slash ? (slash + 1) : info->dlpi_name;
    if (strcmp(base_name, "libmisqlite3.so") != 0) return 0;

    auto *out = static_cast<LoadedElfLookup *>(data);
    out->base = static_cast<uintptr_t>(info->dlpi_addr);
    const Elf64_Dyn *dyn = nullptr;
    for (Elf64_Half i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const Elf64_Dyn *>(out->base + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    auto fix_ptr = [&](uintptr_t v) -> uintptr_t {
        return (v && v < out->base) ? (out->base + v) : v;
    };

    for (const Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
        case DT_SYMTAB:
            out->symtab = reinterpret_cast<const Elf64_Sym *>(fix_ptr(d->d_un.d_ptr));
            break;
        case DT_STRTAB:
            out->strtab = reinterpret_cast<const char *>(fix_ptr(d->d_un.d_ptr));
            break;
        case DT_GNU_HASH:
            out->gnu_hash = reinterpret_cast<const uint32_t *>(fix_ptr(d->d_un.d_ptr));
            break;
        case DT_HASH:
            out->sysv_hash = reinterpret_cast<const uint32_t *>(fix_ptr(d->d_un.d_ptr));
            break;
        default:
            break;
        }
    }
    if (out->symtab && out->strtab && (out->gnu_hash || out->sysv_hash)) {
        out->found = true;
        return 1;
    }
    return 0;
}

void *lookup_elf_sym(const LoadedElfLookup &elf, const char *name) {
    if (!elf.found || !elf.symtab || !elf.strtab) return nullptr;
    if (elf.gnu_hash) {
        const uint32_t nbuckets = elf.gnu_hash[0];
        const uint32_t symoffset = elf.gnu_hash[1];
        const uint32_t bloom_size = elf.gnu_hash[2];
        const uint32_t *buckets = elf.gnu_hash + 4 + bloom_size * 2;
        const uint32_t *chains = buckets + nbuckets;
        const uint32_t h = elf_gnu_hash(name);
        uint32_t idx = buckets[h % nbuckets];
        if (idx >= symoffset) {
            for (;;) {
                const uint32_t ch = chains[idx - symoffset];
                if ((ch | 1u) == (h | 1u)) {
                    const Elf64_Sym &sym = elf.symtab[idx];
                    if (sym.st_shndx != SHN_UNDEF && sym.st_value != 0 &&
                        strcmp(elf.strtab + sym.st_name, name) == 0) {
                        return reinterpret_cast<void *>(elf.base + sym.st_value);
                    }
                }
                if (ch & 1u) break;
                ++idx;
            }
        }
    }
    if (elf.sysv_hash) {
        const uint32_t nbuckets = elf.sysv_hash[0];
        const uint32_t *buckets = elf.sysv_hash + 2;
        const uint32_t *chains = buckets + nbuckets;
        const uint32_t h = elf_sysv_hash(name);
        for (uint32_t idx = buckets[h % nbuckets]; idx != 0; idx = chains[idx]) {
            const Elf64_Sym &sym = elf.symtab[idx];
            if (sym.st_shndx != SHN_UNDEF && sym.st_value != 0 &&
                strcmp(elf.strtab + sym.st_name, name) == 0) {
                return reinterpret_cast<void *>(elf.base + sym.st_value);
            }
        }
    }
    return nullptr;
}

bool resolve_sqlite(SqliteApi *out) {
    static SqliteApi s_api{};
    static bool s_ready = false;
    if (s_ready) {
        *out = s_api;
        return true;
    }

    LoadedElfLookup elf{};
    dl_iterate_phdr(find_misqlite3_phdr_cb, &elf);

    void *lib = nullptr;
    if (!elf.found) {
        lib = dlopen("libmisqlite3.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) lib = dlopen("libsqlite.so", RTLD_NOW | RTLD_NOLOAD);
        if (!lib) {
            slog("split: libmisqlite3.so not loaded in process");
            return false;
        }
    }

    auto sym = [&](const char *name) -> void * {
        return elf.found ? lookup_elf_sym(elf, name) : dlsym(lib, name);
    };

    s_api.open_v2 = reinterpret_cast<decltype(s_api.open_v2)>(sym("sqlite3_open_v2"));
    s_api.exec = reinterpret_cast<decltype(s_api.exec)>(sym("sqlite3_exec"));
    s_api.prepare_v2 = reinterpret_cast<decltype(s_api.prepare_v2)>(sym("sqlite3_prepare_v2"));
    s_api.step = reinterpret_cast<decltype(s_api.step)>(sym("sqlite3_step"));
    s_api.finalize = reinterpret_cast<decltype(s_api.finalize)>(sym("sqlite3_finalize"));
    s_api.close_v2 = reinterpret_cast<decltype(s_api.close_v2)>(sym("sqlite3_close_v2"));
    s_api.busy_timeout = reinterpret_cast<decltype(s_api.busy_timeout)>(sym("sqlite3_busy_timeout"));
    s_api.wal_checkpoint_v2 =
        reinterpret_cast<decltype(s_api.wal_checkpoint_v2)>(sym("sqlite3_wal_checkpoint_v2"));
    s_api.bind_int64 = reinterpret_cast<decltype(s_api.bind_int64)>(sym("sqlite3_bind_int64"));
    s_api.bind_text = reinterpret_cast<decltype(s_api.bind_text)>(sym("sqlite3_bind_text"));
    s_api.bind_null = reinterpret_cast<decltype(s_api.bind_null)>(sym("sqlite3_bind_null"));
    s_api.column_int64 =
        reinterpret_cast<decltype(s_api.column_int64)>(sym("sqlite3_column_int64"));
    s_api.column_text =
        reinterpret_cast<decltype(s_api.column_text)>(sym("sqlite3_column_text"));
    s_api.column_type =
        reinterpret_cast<decltype(s_api.column_type)>(sym("sqlite3_column_type"));
    s_api.errmsg = reinterpret_cast<decltype(s_api.errmsg)>(sym("sqlite3_errmsg"));

    if (!s_api.open_v2 || !s_api.exec || !s_api.prepare_v2 || !s_api.step || !s_api.finalize ||
        !s_api.close_v2 || !s_api.busy_timeout || !s_api.wal_checkpoint_v2 ||
        !s_api.bind_int64 || !s_api.bind_text || !s_api.bind_null || !s_api.column_int64 ||
        !s_api.column_text || !s_api.column_type || !s_api.errmsg) {
        slog("split: missing sqlite3 symbols (elf_found=%d)", elf.found ? 1 : 0);
        return false;
    }
    if (elf.found) {
        slog("split: resolved app libmisqlite3.so at %p", reinterpret_cast<void *>(elf.base));
    } else {
        slog("split: resolved sqlite via RTLD_NOLOAD handle %p", lib);
    }
    s_ready = true;
    *out = s_api;
    return true;
}

struct DbGuard {
    const SqliteApi &sq;
    void *db = nullptr;
    explicit DbGuard(const SqliteApi &api) : sq(api) {}
    ~DbGuard() {
        if (db) sq.close_v2(db);
    }
};

struct StmtGuard {
    const SqliteApi &sq;
    void *stmt = nullptr;
    explicit StmtGuard(const SqliteApi &api) : sq(api) {}
    ~StmtGuard() {
        if (stmt) sq.finalize(stmt);
    }
};

bool exec_sql(const SqliteApi &sq, void *db, const char *sql) {
    int rc = sq.exec(db, sql, nullptr, nullptr, nullptr);
    if (rc != kSqliteOk) {
        slog("split: sql error rc=%d msg=%s", rc, sq.errmsg(db));
        return false;
    }
    return true;
}

std::string col_str(const SqliteApi &sq, void *stmt, int col, bool *is_null = nullptr) {
    if (sq.column_type(stmt, col) == kSqliteNull) {
        if (is_null) *is_null = true;
        return {};
    }
    if (is_null) *is_null = false;
    const unsigned char *p = sq.column_text(stmt, col);
    return p ? reinterpret_cast<const char *>(p) : std::string();
}

void bind_opt_str(const SqliteApi &sq, void *stmt, int idx, const std::string &val, bool is_null) {
    if (is_null) {
        sq.bind_null(stmt, idx);
    } else {
        sq.bind_text(stmt, idx, val.c_str(), static_cast<int>(val.size()), kSqliteTransient);
    }
}

struct ScreenRow {
    int64_t id = 0;
    std::string title;
    bool title_null = true;
    int64_t order = 0;
    int64_t type = 0;
};

struct ItemRow {
    int64_t id = 0;
    std::string title;
    std::string intent;
    int64_t screen = 0;
    int64_t cell_x = 0;
    int64_t cell_y = 0;
    int64_t span_x = 1;
    int64_t span_y = 1;
    int64_t item_type = 0;
    int64_t app_widget_id = -1;
    std::string fallback_key;
};

struct SavedItem {
    int64_t item_id = 0;
    std::string fallback_key;
    int64_t screen_id = 0;
    int64_t cell_x = 0;
    int64_t cell_y = 0;
    int64_t span_x = 1;
    int64_t span_y = 1;
    bool used = false;
};

bool mode_info(int64_t mode_idx, std::string *out_mode, std::string *out_dir) {
    if (mode_idx == 1) {
        *out_mode = "drawer";
        *out_dir = "/data/user_de/0/com.miui.home/databases/drawer";
        return true;
    }
    if (mode_idx == 0) {
        *out_mode = "desktop";
        *out_dir = "/data/user_de/0/com.miui.home/databases";
        return true;
    }
    return false;
}

bool find_active_db(const std::string &dir, const std::string &active_orient, std::string *out_path) {
    struct stat st{};
    const char *preferred[3] = {nullptr, nullptr, nullptr};
    if (active_orient == "port") {
        preferred[0] = "launcher_rotatable5x6.db";
        preferred[1] = "launcher_rotatable4x6.db";
        preferred[2] = "launcher_rotatable6x5.db";
    } else if (active_orient == "land") {
        preferred[0] = "launcher_rotatable6x5.db";
        preferred[1] = "launcher_rotatable5x6.db";
        preferred[2] = "launcher_rotatable4x6.db";
    }

    auto pref_rank = [&](const std::string &path) -> int {
        const char *slash = strrchr(path.c_str(), '/');
        const char *base = slash ? (slash + 1) : path.c_str();
        for (int i = 0; i < 3; ++i) {
            if (preferred[i] && strcmp(base, preferred[i]) == 0) return i;
        }
        return 99;
    };

    DIR *dp = opendir(dir.c_str());
    if (!dp) {
        for (const char *name : preferred) {
            if (!name) continue;
            std::string cand = dir + "/" + name;
            if (stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                *out_path = cand;
                return true;
            }
        }
        return false;
    }

    std::string best_path;
    time_t best_mtime = 0;
    int best_rank = 100;
    struct dirent *ent;
    while ((ent = readdir(dp)) != nullptr) {
        const char *name = ent->d_name;
        if (strncmp(name, "launcher_rotatable", 18) != 0) continue;
        size_t len = strlen(name);
        if (len < 3 || strcmp(name + len - 3, ".db") != 0) continue;
        std::string cand = dir + "/" + name;
        if (stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            int r = pref_rank(cand);
            if (best_path.empty() || st.st_mtime > best_mtime ||
                (st.st_mtime == best_mtime && r < best_rank)) {
                best_path = cand;
                best_mtime = st.st_mtime;
                best_rank = r;
            }
        }
    }
    closedir(dp);
    if (best_path.empty()) return false;
    *out_path = std::move(best_path);
    return true;
}

bool init_sidecar_schema(const SqliteApi &sq, void *db, const std::string &mode) {
    const char *ddl =
        "CREATE TABLE IF NOT EXISTS orient_state ("
        "  mode TEXT PRIMARY KEY,"
        "  active_orient TEXT NOT NULL,"
        "  updated_at INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS orient_screens ("
        "  mode TEXT NOT NULL,"
        "  orient TEXT NOT NULL,"
        "  screen_id INTEGER NOT NULL,"
        "  screen_order INTEGER NOT NULL,"
        "  screen_type INTEGER NOT NULL DEFAULT 0,"
        "  title TEXT,"
        "  PRIMARY KEY (mode, orient, screen_id)"
        ");"
        "CREATE TABLE IF NOT EXISTS orient_items ("
        "  mode TEXT NOT NULL,"
        "  orient TEXT NOT NULL,"
        "  item_id INTEGER NOT NULL,"
        "  fallback_key TEXT NOT NULL,"
        "  screen_id INTEGER NOT NULL,"
        "  cell_x INTEGER NOT NULL,"
        "  cell_y INTEGER NOT NULL,"
        "  span_x INTEGER NOT NULL,"
        "  span_y INTEGER NOT NULL,"
        "  PRIMARY KEY (mode, orient, item_id)"
        ");"
        "CREATE TABLE IF NOT EXISTS orient_meta ("
        "  mode TEXT NOT NULL,"
        "  orient TEXT NOT NULL,"
        "  cols INTEGER NOT NULL,"
        "  rows INTEGER NOT NULL,"
        "  PRIMARY KEY (mode, orient)"
        ");";
    if (!exec_sql(sq, db, ddl)) return false;

    if (g_split_reset) {
        g_split_reset = false;
        const char *del_sqls[] = {
            "DELETE FROM orient_state WHERE mode=?",
            "DELETE FROM orient_screens WHERE mode=?",
            "DELETE FROM orient_items WHERE mode=?",
            "DELETE FROM orient_meta WHERE mode=?",
        };
        for (const char *s : del_sqls) {
            StmtGuard st(sq);
            if (sq.prepare_v2(db, s, -1, &st.stmt, nullptr) == kSqliteOk && st.stmt) {
                sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()),
                             kSqliteTransient);
                sq.step(st.stmt);
            }
        }
        slog("split: reset sidecar state for mode=%s", mode.c_str());
    }
    return true;
}

bool read_active_layout(const SqliteApi &sq, void *db, std::vector<ScreenRow> *screens,
                        std::vector<ItemRow> *items) {
    {
        StmtGuard st(sq);
        const char *sql =
            "SELECT _id, title, screenOrder, screenType FROM screens ORDER BY screenOrder, _id";
        if (sq.prepare_v2(db, sql, -1, &st.stmt, nullptr) != kSqliteOk) {
            slog("split: prepare screens failed: %s", sq.errmsg(db));
            return false;
        }
        int rc;
        while ((rc = sq.step(st.stmt)) == kSqliteRow) {
            ScreenRow r;
            r.id = sq.column_int64(st.stmt, 0);
            r.title = col_str(sq, st.stmt, 1, &r.title_null);
            r.order = sq.column_int64(st.stmt, 2);
            r.type = sq.column_int64(st.stmt, 3);
            screens->push_back(std::move(r));
        }
        if (rc != kSqliteDone) return false;
    }
    {
        StmtGuard st(sq);
        const char *sql =
            "SELECT f._id, f.title, f.intent, f.screen, f.cellX, f.cellY, f.spanX, f.spanY, "
            "f.itemType, f.appWidgetId "
            "FROM favorites f LEFT JOIN screens s ON f.screen = s._id "
            "WHERE f.container = -100 "
            "ORDER BY COALESCE(s.screenOrder, 999999), f.cellY, f.cellX, f._id";
        if (sq.prepare_v2(db, sql, -1, &st.stmt, nullptr) != kSqliteOk) {
            slog("split: prepare favorites failed: %s", sq.errmsg(db));
            return false;
        }
        int rc;
        while ((rc = sq.step(st.stmt)) == kSqliteRow) {
            ItemRow it;
            it.id = sq.column_int64(st.stmt, 0);
            it.title = col_str(sq, st.stmt, 1);
            it.intent = col_str(sq, st.stmt, 2);
            it.screen = sq.column_int64(st.stmt, 3);
            it.cell_x = sq.column_int64(st.stmt, 4);
            it.cell_y = sq.column_int64(st.stmt, 5);
            it.span_x = sq.column_int64(st.stmt, 6);
            it.span_y = sq.column_int64(st.stmt, 7);
            it.item_type = sq.column_int64(st.stmt, 8);
            it.app_widget_id = sq.column_int64(st.stmt, 9);
            it.fallback_key = std::to_string(it.item_type) + "|" + it.intent + "|" +
                              std::to_string(it.app_widget_id) + "|" + it.title;
            items->push_back(std::move(it));
        }
        if (rc != kSqliteDone) return false;
    }
    return true;
}

bool read_sidecar_state(const SqliteApi &sq, void *sidecar, const std::string &mode,
                        std::string *out_active_orient) {
    StmtGuard st(sq);
    const char *sql = "SELECT active_orient FROM orient_state WHERE mode=?";
    if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return false;
    sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
    int rc = sq.step(st.stmt);
    if (rc == kSqliteRow) {
        *out_active_orient = col_str(sq, st.stmt, 0);
        return true;
    }
    out_active_orient->clear();
    return rc == kSqliteDone;
}

bool read_sidecar_meta(const SqliteApi &sq, void *sidecar, const std::string &mode,
                       const std::string &orient, int *out_cols, int *out_rows) {
    StmtGuard st(sq);
    const char *sql = "SELECT cols, rows FROM orient_meta WHERE mode=? AND orient=?";
    if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return false;
    sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
    sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
    if (sq.step(st.stmt) == kSqliteRow) {
        *out_cols = static_cast<int>(sq.column_int64(st.stmt, 0));
        *out_rows = static_cast<int>(sq.column_int64(st.stmt, 1));
        return true;
    }
    return false;
}

bool read_sidecar_layout(const SqliteApi &sq, void *sidecar, const std::string &mode,
                         const std::string &orient, std::vector<ScreenRow> *screens,
                         std::vector<SavedItem> *items) {
    {
        StmtGuard st(sq);
        const char *sql =
            "SELECT screen_id, title, screen_order, screen_type FROM orient_screens "
            "WHERE mode=? AND orient=? ORDER BY screen_order, screen_id";
        if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return false;
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
        while (sq.step(st.stmt) == kSqliteRow) {
            ScreenRow r;
            r.id = sq.column_int64(st.stmt, 0);
            r.title = col_str(sq, st.stmt, 1, &r.title_null);
            r.order = sq.column_int64(st.stmt, 2);
            r.type = sq.column_int64(st.stmt, 3);
            screens->push_back(std::move(r));
        }
    }
    {
        StmtGuard st(sq);
        const char *sql =
            "SELECT item_id, fallback_key, screen_id, cell_x, cell_y, span_x, span_y "
            "FROM orient_items WHERE mode=? AND orient=?";
        if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return false;
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
        while (sq.step(st.stmt) == kSqliteRow) {
            SavedItem s;
            s.item_id = sq.column_int64(st.stmt, 0);
            s.fallback_key = col_str(sq, st.stmt, 1);
            s.screen_id = sq.column_int64(st.stmt, 2);
            s.cell_x = sq.column_int64(st.stmt, 3);
            s.cell_y = sq.column_int64(st.stmt, 4);
            s.span_x = sq.column_int64(st.stmt, 5);
            s.span_y = sq.column_int64(st.stmt, 6);
            items->push_back(std::move(s));
        }
    }
    return true;
}

bool save_sidecar_layout(const SqliteApi &sq, void *sidecar, const std::string &mode,
                         const std::string &orient, int grid_cols, int grid_rows,
                         const std::vector<ScreenRow> &screens,
                         const std::vector<ItemRow> &items, const std::string *new_active_orient,
                         int64_t now_ms) {
    if (!exec_sql(sq, sidecar, "BEGIN IMMEDIATE")) return false;

    auto rollback_fail = [&]() {
        exec_sql(sq, sidecar, "ROLLBACK");
        return false;
    };

    {
        StmtGuard st(sq);
        if (sq.prepare_v2(sidecar, "DELETE FROM orient_screens WHERE mode=? AND orient=?", -1,
                          &st.stmt, nullptr) != kSqliteOk)
            return rollback_fail();
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }
    {
        StmtGuard st(sq);
        if (sq.prepare_v2(sidecar, "DELETE FROM orient_items WHERE mode=? AND orient=?", -1,
                          &st.stmt, nullptr) != kSqliteOk)
            return rollback_fail();
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }
    {
        const char *sql =
            "INSERT INTO orient_screens (mode, orient, screen_id, screen_order, screen_type, title) "
            "VALUES (?, ?, ?, ?, ?, ?)";
        for (const auto &s : screens) {
            StmtGuard st(sq);
            if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk)
                return rollback_fail();
            sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
            sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()),
                         kSqliteTransient);
            sq.bind_int64(st.stmt, 3, s.id);
            sq.bind_int64(st.stmt, 4, s.order);
            sq.bind_int64(st.stmt, 5, s.type);
            bind_opt_str(sq, st.stmt, 6, s.title, s.title_null);
            if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
        }
    }
    {
        const char *sql =
            "INSERT INTO orient_items (mode, orient, item_id, fallback_key, screen_id, cell_x, "
            "cell_y, span_x, span_y) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)";
        for (const auto &it : items) {
            StmtGuard st(sq);
            if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk)
                return rollback_fail();
            sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
            sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()),
                         kSqliteTransient);
            sq.bind_int64(st.stmt, 3, it.id);
            sq.bind_text(st.stmt, 4, it.fallback_key.c_str(),
                         static_cast<int>(it.fallback_key.size()), kSqliteTransient);
            sq.bind_int64(st.stmt, 5, it.screen);
            sq.bind_int64(st.stmt, 6, it.cell_x);
            sq.bind_int64(st.stmt, 7, it.cell_y);
            sq.bind_int64(st.stmt, 8, it.span_x);
            sq.bind_int64(st.stmt, 9, it.span_y);
            if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
        }
    }
    {
        StmtGuard st(sq);
        const char *sql =
            "INSERT OR REPLACE INTO orient_meta (mode, orient, cols, rows) VALUES (?, ?, ?, ?)";
        if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return rollback_fail();
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, orient.c_str(), static_cast<int>(orient.size()), kSqliteTransient);
        sq.bind_int64(st.stmt, 3, grid_cols);
        sq.bind_int64(st.stmt, 4, grid_rows);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }
    if (new_active_orient) {
        StmtGuard st(sq);
        const char *sql =
            "INSERT OR REPLACE INTO orient_state (mode, active_orient, updated_at) VALUES (?, ?, ?)";
        if (sq.prepare_v2(sidecar, sql, -1, &st.stmt, nullptr) != kSqliteOk) return rollback_fail();
        sq.bind_text(st.stmt, 1, mode.c_str(), static_cast<int>(mode.size()), kSqliteTransient);
        sq.bind_text(st.stmt, 2, new_active_orient->c_str(),
                     static_cast<int>(new_active_orient->size()), kSqliteTransient);
        sq.bind_int64(st.stmt, 3, now_ms);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }

    return exec_sql(sq, sidecar, "COMMIT");
}

struct OccupancyGrid {
    int cols;
    int rows;
    std::vector<uint8_t> cells;
    OccupancyGrid(int c, int r) : cols(c), rows(r), cells(static_cast<size_t>(c * r), 0) {}

    bool can_place(int x, int y, int sx, int sy) const {
        if (x < 0 || y < 0 || sx <= 0 || sy <= 0 || x + sx > cols || y + sy > rows) return false;
        for (int dy = 0; dy < sy; ++dy) {
            for (int dx = 0; dx < sx; ++dx) {
                if (cells[static_cast<size_t>((y + dy) * cols + (x + dx))]) return false;
            }
        }
        return true;
    }

    void mark(int x, int y, int sx, int sy) {
        for (int dy = 0; dy < sy; ++dy) {
            for (int dx = 0; dx < sx; ++dx) {
                cells[static_cast<size_t>((y + dy) * cols + (x + dx))] = 1;
            }
        }
    }

    bool find_first(int sx, int sy, int *out_x, int *out_y) const {
        for (int y = 0; y <= rows - sy; ++y) {
            for (int x = 0; x <= cols - sx; ++x) {
                if (can_place(x, y, sx, sy)) {
                    *out_x = x;
                    *out_y = y;
                    return true;
                }
            }
        }
        return false;
    }
};

void prune_trailing_empty_screens(std::vector<ScreenRow> *screens,
                                  const std::vector<ItemRow> &items) {
    std::unordered_set<int64_t> used_screens;
    for (const auto &it : items) used_screens.insert(it.screen);
    while (screens->size() > 1 &&
           used_screens.find(screens->back().id) == used_screens.end()) {
        screens->pop_back();
    }
    for (size_t i = 0; i < screens->size(); ++i) {
        (*screens)[i].order = static_cast<int64_t>(i);
    }
}

int64_t max_col_extent(const std::vector<ItemRow> &items) {
    int64_t mx = 0;
    for (const auto &it : items) {
        const int64_t ext = it.cell_x + std::max<int64_t>(1, it.span_x);
        if (ext > mx) mx = ext;
    }
    return mx;
}

int64_t max_saved_col_extent(const std::vector<SavedItem> &items) {
    int64_t mx = 0;
    for (const auto &it : items) {
        const int64_t ext = it.cell_x + std::max<int64_t>(1, it.span_x);
        if (ext > mx) mx = ext;
    }
    return mx;
}

int64_t max_row_extent(const std::vector<ItemRow> &items) {
    int64_t mx = 0;
    for (const auto &it : items) {
        const int64_t ext = it.cell_y + std::max<int64_t>(1, it.span_y);
        if (ext > mx) mx = ext;
    }
    return mx;
}

int64_t max_saved_row_extent(const std::vector<SavedItem> &items) {
    int64_t mx = 0;
    for (const auto &it : items) {
        const int64_t ext = it.cell_y + std::max<int64_t>(1, it.span_y);
        if (ext > mx) mx = ext;
    }
    return mx;
}

void build_target_layout(int cols, int rows, const std::vector<ItemRow> &live_items,
                         const std::vector<ScreenRow> &saved_screens,
                         std::vector<SavedItem> &saved_items, std::vector<ScreenRow> *out_screens,
                         std::vector<ItemRow> *out_items, size_t *out_overflow_cnt) {
    out_screens->clear();
    out_items->clear();

    std::vector<OccupancyGrid> grids;
    std::unordered_map<int64_t, size_t> screen_idx_by_id;
    int64_t next_screen_id = 1;

    auto add_screen = [&](const ScreenRow &sr) -> size_t {
        size_t idx = out_screens->size();
        out_screens->push_back(sr);
        grids.emplace_back(cols, rows);
        screen_idx_by_id[sr.id] = idx;
        if (sr.id >= next_screen_id) next_screen_id = sr.id + 1;
        return idx;
    };

    if (saved_items.empty()) {
        add_screen(ScreenRow{1, "", false, 0, 0});
    } else if (saved_screens.empty()) {
        add_screen(ScreenRow{1, "", false, 0, 0});
    } else {
        for (const auto &sr : saved_screens) {
            if (screen_idx_by_id.find(sr.id) == screen_idx_by_id.end()) {
                add_screen(sr);
            }
        }
    }

    std::unordered_map<int64_t, size_t> saved_by_id;
    for (size_t i = 0; i < saved_items.size(); ++i) {
        saved_by_id[saved_items[i].item_id] = i;
    }

    std::vector<ItemRow> overflow;
    for (const auto &live : live_items) {
        int sx = static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(live.span_x, cols)));
        int sy = static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(live.span_y, rows)));

        if (saved_items.empty()) {
            ItemRow placed = live;
            placed.span_x = sx;
            placed.span_y = sy;
            overflow.push_back(std::move(placed));
            continue;
        }

        SavedItem *match = nullptr;
        auto it_id = saved_by_id.find(live.id);
        if (it_id != saved_by_id.end() && !saved_items[it_id->second].used) {
            match = &saved_items[it_id->second];
        } else if (!live.fallback_key.empty()) {
            for (auto &cand : saved_items) {
                if (!cand.used && cand.fallback_key == live.fallback_key) {
                    match = &cand;
                    break;
                }
            }
        }

        if (match) {
            match->used = true;
            int msx = static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(match->span_x, cols)));
            int msy = static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(match->span_y, rows)));
            auto sit = screen_idx_by_id.find(match->screen_id);
            if (sit != screen_idx_by_id.end() &&
                grids[sit->second].can_place(static_cast<int>(match->cell_x),
                                             static_cast<int>(match->cell_y), msx, msy)) {
                grids[sit->second].mark(static_cast<int>(match->cell_x),
                                        static_cast<int>(match->cell_y), msx, msy);
                ItemRow placed = live;
                placed.screen = match->screen_id;
                placed.cell_x = match->cell_x;
                placed.cell_y = match->cell_y;
                placed.span_x = msx;
                placed.span_y = msy;
                out_items->push_back(std::move(placed));
                continue;
            }
        }

        ItemRow ov = live;
        ov.span_x = sx;
        ov.span_y = sy;
        overflow.push_back(std::move(ov));
    }

    *out_overflow_cnt = saved_items.empty() ? 0 : overflow.size();

    for (auto &ov : overflow) {
        int sx = static_cast<int>(ov.span_x);
        int sy = static_cast<int>(ov.span_y);
        bool placed = false;

        if (saved_items.empty()) {
            // First-time packing: fill earlier screens in order before appending.
            for (size_t i = 0; i < grids.size(); ++i) {
                int px = 0, py = 0;
                if (grids[i].find_first(sx, sy, &px, &py)) {
                    grids[i].mark(px, py, sx, sy);
                    ov.screen = (*out_screens)[i].id;
                    ov.cell_x = px;
                    ov.cell_y = py;
                    out_items->push_back(std::move(ov));
                    placed = true;
                    break;
                }
            }
        } else {
            // New/overflow items: try last screen first, then earlier screens.
            for (size_t rev = grids.size(); rev > 0; --rev) {
                size_t i = rev - 1;
                int px = 0, py = 0;
                if (grids[i].find_first(sx, sy, &px, &py)) {
                    grids[i].mark(px, py, sx, sy);
                    ov.screen = (*out_screens)[i].id;
                    ov.cell_x = px;
                    ov.cell_y = py;
                    out_items->push_back(std::move(ov));
                    placed = true;
                    break;
                }
            }
        }

        if (!placed) {
            size_t ni = add_screen(ScreenRow{next_screen_id, "", false,
                                             static_cast<int64_t>(out_screens->size()), 0});
            grids[ni].mark(0, 0, sx, sy);
            ov.screen = (*out_screens)[ni].id;
            ov.cell_x = 0;
            ov.cell_y = 0;
            out_items->push_back(std::move(ov));
        }
    }

    // Prune trailing empty screens (keep at least 1).
    std::unordered_set<int64_t> used_screens;
    for (const auto &it : *out_items) used_screens.insert(it.screen);
    while (out_screens->size() > 1 &&
           used_screens.find(out_screens->back().id) == used_screens.end()) {
        out_screens->pop_back();
    }
    for (size_t i = 0; i < out_screens->size(); ++i) {
        (*out_screens)[i].order = static_cast<int64_t>(i);
    }
}

bool write_active_layout(const SqliteApi &sq, void *active_db,
                         const std::vector<ScreenRow> &screens,
                         const std::vector<ItemRow> &items) {
    if (!exec_sql(sq, active_db, "BEGIN IMMEDIATE")) return false;
    auto rollback_fail = [&]() {
        exec_sql(sq, active_db, "ROLLBACK");
        return false;
    };

    if (!exec_sql(sq, active_db, "DELETE FROM screens")) return rollback_fail();

    const char *ins_scr =
        "INSERT INTO screens (_id, title, screenOrder, screenType) VALUES (?, ?, ?, ?)";
    for (const auto &s : screens) {
        StmtGuard st(sq);
        if (sq.prepare_v2(active_db, ins_scr, -1, &st.stmt, nullptr) != kSqliteOk)
            return rollback_fail();
        sq.bind_int64(st.stmt, 1, s.id);
        bind_opt_str(sq, st.stmt, 2, s.title, s.title_null);
        sq.bind_int64(st.stmt, 3, s.order);
        sq.bind_int64(st.stmt, 4, s.type);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }

    const char *upd_fav =
        "UPDATE favorites SET screen=?, cellX=?, cellY=?, spanX=?, spanY=? "
        "WHERE _id=? AND container=-100";
    for (const auto &it : items) {
        StmtGuard st(sq);
        if (sq.prepare_v2(active_db, upd_fav, -1, &st.stmt, nullptr) != kSqliteOk)
            return rollback_fail();
        sq.bind_int64(st.stmt, 1, it.screen);
        sq.bind_int64(st.stmt, 2, it.cell_x);
        sq.bind_int64(st.stmt, 3, it.cell_y);
        sq.bind_int64(st.stmt, 4, it.span_x);
        sq.bind_int64(st.stmt, 5, it.span_y);
        sq.bind_int64(st.stmt, 6, it.id);
        if (sq.step(st.stmt) != kSqliteDone) return rollback_fail();
    }

    if (!exec_sql(sq, active_db, "COMMIT")) return rollback_fail();
    sq.wal_checkpoint_v2(active_db, nullptr, kSqliteCheckpointPassive, nullptr, nullptr);
    return true;
}

int64_t g_last_reload_ms = 0;
int64_t g_last_cols = 0;
KpadSwapPlan g_last_plan{};

} // namespace

void kpad_split_set_reset(bool reset) { g_split_reset = reset; }

bool kpad_split_sync_pref_xml(int64_t mode_idx, bool is_vertical) {
    const char *key = nullptr;
    if (mode_idx == 1) key = "is_vertical_data_in_db_on_drawer_mode";
    else if (mode_idx == 0) key = "is_vertical_data_in_db_on_desktop_mode";
    else return false;

    const char *xml_path =
        "/data/user_de/0/com.miui.home/shared_prefs/launcher_sharedpreference.xml";
    const char *tmp_path =
        "/data/user_de/0/com.miui.home/shared_prefs/launcher_sharedpreference.xml.kpadtmp";

    FILE *fp = fopen(xml_path, "re");
    if (!fp) return false;
    std::string content;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) content.append(buf, n);
    fclose(fp);
    if (content.empty()) return false;

    const std::string want_val = is_vertical ? "true" : "false";
    const std::string needle = std::string("name=\"") + key + "\"";
    size_t pos = content.find(needle);
    if (pos != std::string::npos) {
        size_t tag_end = content.find('>', pos);
        if (tag_end == std::string::npos) tag_end = content.size();
        size_t val_pos = content.find("value=\"", pos);
        if (val_pos != std::string::npos && val_pos < tag_end) {
            size_t q1 = val_pos + 7;
            size_t q2 = content.find('"', q1);
            if (q2 != std::string::npos && q2 < tag_end) {
                if (content.compare(q1, q2 - q1, want_val) == 0) return true;
                content.replace(q1, q2 - q1, want_val);
            }
        }
    } else {
        size_t map_end = content.rfind("</map>");
        if (map_end == std::string::npos) return false;
        std::string ins = std::string("    <boolean name=\"") + key + "\" value=\"" + want_val +
                          "\" />\n";
        content.insert(map_end, ins);
    }

    FILE *out = fopen(tmp_path, "we");
    if (!out) return false;
    bool ok = fwrite(content.data(), 1, content.size(), out) == content.size() && fflush(out) == 0;
    fclose(out);
    if (!ok) {
        remove(tmp_path);
        return false;
    }
    chmod(tmp_path, 0600);
    if (rename(tmp_path, xml_path) != 0) {
        remove(tmp_path);
        return false;
    }
    slog("split: xml pref synced %s=%s", key, want_val.c_str());
    return true;
}

extern "C" const KpadSwapPlan *kpad_split_get_last_plan() {
    return (g_last_plan.screen_count > 0 && g_last_plan.item_count > 0) ? &g_last_plan : nullptr;
}

extern "C" void kpad_split_mark_hotswap_done(int64_t total_us) {
    g_last_reload_ms = 0;
    slog("split: hotswap completed in %lld us (cols=%lld screens=%d items=%d)",
         static_cast<long long>(total_us), static_cast<long long>(g_last_plan.new_cols),
         g_last_plan.screen_count, g_last_plan.item_count);
}

extern "C" int kpad_split_on_orient(int64_t new_cols, int64_t mode_idx,
                                    const KpadLiveSnapshot *live_mem) {
    if (new_cols != 6 && new_cols != 5 && new_cols != 4) {
        slog("split: ignoring cols=%lld mode=%lld", static_cast<long long>(new_cols),
             static_cast<long long>(mode_idx));
        return 0;
    }

    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t now_ms = static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;

    if (g_last_cols == new_cols) {
        if (g_last_reload_ms > 0 && (now_ms - g_last_reload_ms) < 5000) {
            slog("split: reload completed in %lld ms (cols=%lld)",
                 static_cast<long long>(now_ms - g_last_reload_ms),
                 static_cast<long long>(new_cols));
            g_last_reload_ms = 0;
        }
        return 0;
    }
    if (g_last_reload_ms > 0 && (now_ms - g_last_reload_ms) < 800) {
        slog("split: debounce skip %lld->%lld (%lld ms)", static_cast<long long>(g_last_cols),
             static_cast<long long>(new_cols), static_cast<long long>(now_ms - g_last_reload_ms));
        return 0;
    }

    std::string mode, db_dir;
    if (!mode_info(mode_idx, &mode, &db_dir)) {
        slog("split: ignoring mode_idx=%lld", static_cast<long long>(mode_idx));
        return 0;
    }

    SqliteApi sq{};
    if (!resolve_sqlite(&sq)) return 0;

    if (mkdir(kSidecarDir, 0700) != 0 && errno != EEXIST) {
        slog("split: mkdir %s failed errno=%d", kSidecarDir, errno);
        return 0;
    }

    DbGuard sidecar(sq), active(sq);
    int rc = sq.open_v2(kSidecarPath, &sidecar.db, kSqliteOpenRwcMutex, nullptr);
    if (rc != kSqliteOk || !sidecar.db) {
        slog("split: open sidecar failed rc=%d", rc);
        return 0;
    }
    sq.busy_timeout(sidecar.db, 1000);
    if (!init_sidecar_schema(sq, sidecar.db, mode)) return 0;

    std::string active_orient;
    if (!read_sidecar_state(sq, sidecar.db, mode, &active_orient)) return 0;

    std::string active_db_path;
    if (!find_active_db(db_dir, active_orient, &active_db_path)) {
        slog("split: active DB not found for mode=%s", mode.c_str());
        return 0;
    }

    rc = sq.open_v2(active_db_path.c_str(), &active.db, kSqliteOpenRwMutex, nullptr);
    if (rc != kSqliteOk || !active.db) {
        slog("split: open active DB %s failed rc=%d", active_db_path.c_str(), rc);
        return 0;
    }
    sq.busy_timeout(active.db, 1000);

    std::vector<ScreenRow> live_screens;
    std::vector<ItemRow> live_items;
    if (!read_active_layout(sq, active.db, &live_screens, &live_items)) return 0;

    if (live_mem && live_mem->screen_count > 0 &&
        live_mem->item_count == static_cast<int>(live_items.size())) {
        std::unordered_map<int64_t, const KpadSwapItem *> mem_by_id;
        mem_by_id.reserve(static_cast<size_t>(live_mem->item_count));
        for (int i = 0; i < live_mem->item_count; ++i) {
            mem_by_id[live_mem->items[i].id] = &live_mem->items[i];
        }
        bool exact_match = (static_cast<int>(mem_by_id.size()) == live_mem->item_count);
        if (exact_match) {
            for (const auto &it : live_items) {
                if (mem_by_id.find(it.id) == mem_by_id.end()) {
                    exact_match = false;
                    break;
                }
            }
        }
        if (exact_match) {
            for (auto &it : live_items) {
                const KpadSwapItem *m = mem_by_id[it.id];
                it.screen = m->screen_id;
                it.cell_x = m->cell_x;
                it.cell_y = m->cell_y;
                it.span_x = m->span_x;
                it.span_y = m->span_y;
            }
            std::unordered_map<int64_t, ScreenRow> old_scr_by_id;
            for (const auto &s : live_screens) old_scr_by_id[s.id] = s;
            std::vector<ScreenRow> overlaid_screens;
            overlaid_screens.reserve(static_cast<size_t>(live_mem->screen_count));
            for (int i = 0; i < live_mem->screen_count; ++i) {
                ScreenRow sr{};
                sr.id = live_mem->screens[i].id;
                sr.order = i;
                sr.type = live_mem->screens[i].type;
                auto oit = old_scr_by_id.find(sr.id);
                if (oit != old_scr_by_id.end()) {
                    sr.title = oit->second.title;
                    sr.title_null = oit->second.title_null;
                }
                overlaid_screens.push_back(std::move(sr));
            }
            live_screens = std::move(overlaid_screens);
        }
    }

    const std::string new_orient = (new_cols == 6) ? "land" : "port";
    const int target_cols = (new_orient == "land") ? 6 : static_cast<int>(new_cols);
    const int target_rows = (new_orient == "land") ? 5 : 6;

    // Case A: first run ever for this mode.
    if (active_orient.empty()) {
        prune_trailing_empty_screens(&live_screens, live_items);
        if (!save_sidecar_layout(sq, sidecar.db, mode, new_orient, target_cols, target_rows,
                                 live_screens, live_items, &new_orient, now_ms)) {
            return 0;
        }
        g_last_cols = new_cols;
        slog("split: baseline initialized mode=%s orient=%s cols=%d screens=%zu items=%zu",
             mode.c_str(), new_orient.c_str(), target_cols, live_screens.size(), live_items.size());
        return 0;
    }

    // Case B: cold start already aligned to current orientation.
    if (g_last_cols == 0 && active_orient == new_orient) {
        std::vector<ScreenRow> saved_screens;
        std::vector<SavedItem> saved_items;
        read_sidecar_layout(sq, sidecar.db, mode, new_orient, &saved_screens, &saved_items);
        int saved_cols = (new_orient == "land") ? 6 : 4;
        int saved_rows = (new_orient == "land") ? 5 : 6;
        read_sidecar_meta(sq, sidecar.db, mode, new_orient, &saved_cols, &saved_rows);

        const int64_t live_max_x = max_col_extent(live_items);
        const int64_t saved_max_x = max_saved_col_extent(saved_items);
        const bool grid_changed =
            (new_orient == "port" && !saved_items.empty() && saved_cols != target_cols);
        const bool corrupted =
            !saved_items.empty() &&
            ((new_orient == "port" && live_max_x > target_cols) ||
             (new_orient == "land" && live_max_x <= 5 && saved_max_x > 5));
        if (grid_changed || corrupted) {
            if (grid_changed) {
                slog("split: repacking %s on cold-start for grid change %d->%d",
                     new_orient.c_str(), saved_cols, target_cols);
                saved_screens.clear();
                saved_items.clear();
            }
            std::vector<ScreenRow> target_screens;
            std::vector<ItemRow> target_items;
            size_t overflow_cnt = 0;
            build_target_layout(target_cols, target_rows, live_items, saved_screens, saved_items,
                                &target_screens, &target_items, &overflow_cnt);
            if (write_active_layout(sq, active.db, target_screens, target_items)) {
                save_sidecar_layout(sq, sidecar.db, mode, new_orient, target_cols, target_rows,
                                    target_screens, target_items, &new_orient, now_ms);
                g_last_plan.screen_count = 0;
                g_last_plan.item_count = 0;
                g_last_plan.new_cols = new_cols;
                g_last_plan.swap_us = 0;
                if (target_screens.size() <= 32 && target_items.size() <= 512) {
                    g_last_plan.screen_count = static_cast<int>(target_screens.size());
                    for (size_t i = 0; i < target_screens.size(); ++i) {
                        g_last_plan.screens[i] = {target_screens[i].id, target_screens[i].order,
                                                  target_screens[i].type};
                    }
                    g_last_plan.item_count = static_cast<int>(target_items.size());
                    for (size_t i = 0; i < target_items.size(); ++i) {
                        const auto &it = target_items[i];
                        g_last_plan.items[i] = {it.id, it.screen, it.cell_x, it.cell_y, it.span_x,
                                                it.span_y};
                    }
                }
                g_last_cols = new_cols;
                g_last_reload_ms = now_ms;
                slog("split: cold-start %s mode=%s orient=%s live_maxx=%lld "
                     "saved_maxx=%lld screens=%zu items=%zu",
                     grid_changed ? "repacked" : "self-healed", mode.c_str(), new_orient.c_str(),
                     static_cast<long long>(live_max_x), static_cast<long long>(saved_max_x),
                     target_screens.size(), target_items.size());
                return 1;
            }
        }
        prune_trailing_empty_screens(&live_screens, live_items);
        save_sidecar_layout(sq, sidecar.db, mode, new_orient, target_cols, target_rows,
                            live_screens, live_items, nullptr, now_ms);
        g_last_cols = new_cols;
        slog("split: cold-start aligned mode=%s orient=%s cols=%d screens=%zu items=%zu",
             mode.c_str(), new_orient.c_str(), target_cols, live_screens.size(), live_items.size());
        return 0;
    }

    // Same orientation already active (e.g. initial g_last_cols update): no swap needed.
    if (active_orient == new_orient) {
        g_last_cols = new_cols;
        return 0;
    }

    // Case C: orientation swap (active_orient -> new_orient).
    const bool is_cold_start = (g_last_cols == 0);
    struct timespec t0{}, t1{};
    clock_gettime(CLOCK_MONOTONIC, &t0);

    const std::string old_orient = active_orient;
    int old_cols = (old_orient == "land") ? 6 : 4;
    int old_rows = (old_orient == "land") ? 5 : 6;
    read_sidecar_meta(sq, sidecar.db, mode, old_orient, &old_cols, &old_rows);
    prune_trailing_empty_screens(&live_screens, live_items);

    bool protect_old_sidecar = false;
    if (is_cold_start) {
        std::vector<ScreenRow> saved_old_screens;
        std::vector<SavedItem> saved_old_items;
        read_sidecar_layout(sq, sidecar.db, mode, old_orient, &saved_old_screens, &saved_old_items);
        if (!saved_old_items.empty() &&
            ((old_orient == "land" && max_col_extent(live_items) <= 5 &&
              max_saved_col_extent(saved_old_items) > 5) ||
             (old_orient == "port" && max_row_extent(live_items) <= 5 &&
              max_saved_row_extent(saved_old_items) > 5))) {
            protect_old_sidecar = true;
            slog("split: cold-start protected sidecar %s from clamped live DB", old_orient.c_str());
        }
    }
    if (!protect_old_sidecar &&
        !save_sidecar_layout(sq, sidecar.db, mode, old_orient, old_cols, old_rows,
                             live_screens, live_items, nullptr, now_ms)) {
        return 0;
    }

    std::vector<ScreenRow> saved_screens;
    std::vector<SavedItem> saved_items;
    if (!read_sidecar_layout(sq, sidecar.db, mode, new_orient, &saved_screens, &saved_items)) {
        return 0;
    }
    int saved_cols = (new_orient == "land") ? 6 : 4;
    int saved_rows = (new_orient == "land") ? 5 : 6;
    read_sidecar_meta(sq, sidecar.db, mode, new_orient, &saved_cols, &saved_rows);
    if (new_orient == "port" && !saved_items.empty() && saved_cols != target_cols) {
        slog("split: repacking %s for grid change %d->%d", new_orient.c_str(), saved_cols,
             target_cols);
        saved_screens.clear();
        saved_items.clear();
    }

    std::vector<ScreenRow> target_screens;
    std::vector<ItemRow> target_items;
    size_t overflow_cnt = 0;
    build_target_layout(target_cols, target_rows, live_items, saved_screens, saved_items,
                        &target_screens, &target_items, &overflow_cnt);

    if (!write_active_layout(sq, active.db, target_screens, target_items)) {
        slog("split: active DB write failed, aborted swap");
        return 0;
    }

    if (!save_sidecar_layout(sq, sidecar.db, mode, new_orient, target_cols, target_rows,
                             target_screens, target_items, &new_orient, now_ms)) {
        slog("split: sidecar update failed after active DB swap");
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    const int64_t us = (static_cast<int64_t>(t1.tv_sec) - t0.tv_sec) * 1000000LL +
                       (t1.tv_nsec - t0.tv_nsec) / 1000LL;

    g_last_plan.screen_count = 0;
    g_last_plan.item_count = 0;
    g_last_plan.new_cols = new_cols;
    g_last_plan.swap_us = us;
    if (target_screens.size() <= 32 && target_items.size() <= 512) {
        g_last_plan.screen_count = static_cast<int>(target_screens.size());
        for (size_t i = 0; i < target_screens.size(); ++i) {
            g_last_plan.screens[i] = {target_screens[i].id, target_screens[i].order,
                                      target_screens[i].type};
        }
        g_last_plan.item_count = static_cast<int>(target_items.size());
        for (size_t i = 0; i < target_items.size(); ++i) {
            const auto &it = target_items[i];
            g_last_plan.items[i] = {it.id, it.screen, it.cell_x, it.cell_y, it.span_x, it.span_y};
        }
    }

    g_last_cols = new_cols;
    g_last_reload_ms = now_ms;
    const char *db_base = strrchr(active_db_path.c_str(), '/');
    db_base = db_base ? (db_base + 1) : active_db_path.c_str();
    slog("split: swapped %s->%s mode=%s db=%s screens=%zu items=%zu overflow=%zu (%lld us)",
         old_orient.c_str(), new_orient.c_str(), mode.c_str(), db_base, target_screens.size(),
         target_items.size(), overflow_cnt, static_cast<long long>(us));
    return 1;
}

extern "C" void kpad_split_pre_load(int64_t new_cols, int64_t mode_idx) {
    if (g_last_cols != 0 || (new_cols != 4 && new_cols != 5 && new_cols != 6)) return;
    if (kpad_split_on_orient(new_cols, mode_idx, nullptr) == 1) {
        g_last_reload_ms = 0;
        kpad_split_sync_pref_xml(mode_idx, new_cols != 6);
        slog("split: pre-load aligned DB before loadData (cols=%lld mode=%lld)",
             static_cast<long long>(new_cols), static_cast<long long>(mode_idx));
    }
}
