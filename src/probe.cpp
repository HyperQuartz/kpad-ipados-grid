// Read-only probe for HyperOS 4 (com.miui.home) grid geometry.
// It scans RX PT_LOAD segments for the instruction patterns documented in
// HyperCeiler's OS4 home grid resolvers, logs matches, and ships the report
// to a TCP sink on the dev machine. It never writes to the launcher.

#include <android/log.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "zygisk.hpp"

#define LOG_TAG "KPAD_GRID"

namespace {

// Dev machine sink (set to your PC LAN IP). Keep in sync with tools/logsink.py.
constexpr const char *kSinkHost = "127.0.0.1";
constexpr int kSinkPort = 8768;

std::string g_report;
std::string g_pkg;

// NyaZygisk hands us a null nice_name, so identify the process ourselves.
std::string self_cmdline() {
    char buf[256] = {};
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    return std::string(buf);
}

bool maps_have_launcher_lib() {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return false;
    std::string data;
    char buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) data.append(buf, static_cast<size_t>(n));
    close(fd);
    return data.find("hyper") != std::string::npos || data.find("miui.home") != std::string::npos ||
           data.find("launcher") != std::string::npos;
}

void log_both(int prio, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void log_both(int prio, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    __android_log_write(prio, LOG_TAG, buf);
    __android_log_buf_write(LOG_ID_CRASH, prio, LOG_TAG, buf);
    g_report += buf;
    g_report += '\n';
}
#define LOGI(...) log_both(ANDROID_LOG_INFO, __VA_ARGS__)

constexpr uint32_t kCap = 0x4ee0f422;
constexpr uint32_t kLegacy0 = 0x91000420;
constexpr uint32_t kLegacy1 = 0x9e620000;
constexpr uint32_t kHandler0 = 0x1e613802;
constexpr uint32_t kHandler1 = 0x91000464;
constexpr uint32_t kHandler2 = 0x9e620080;
constexpr uint32_t kHandler3 = 0x1e600841;
constexpr uint32_t kHandler4 = 0xfc407000;

struct Segment {
    const char *path;
    uintptr_t base;
    const uint8_t *start;
    size_t size;
};

bool is_own_module(const char *path) {
    return path && (strstr(path, "kpad_grid") || strstr(path, "kpad-ipados"));
}

uint32_t load_word(const uint8_t *p) {
    uint32_t w = 0;
    memcpy(&w, p, sizeof(w));
    return w;
}

void log_context(const Segment &seg, size_t off, const char *why) {
    const size_t words = 12;
    size_t first = off > (words / 2) * 4 ? off - (words / 2) * 4 : 0;
    LOGI("HIT %s path=%s base=%p off=0x%zx", why, seg.path, (void *)seg.base, off);
    char line[256];
    int n = 0;
    for (size_t i = 0; i < words && first + i * 4 + 4 <= seg.size; ++i) {
        n += snprintf(line + n, sizeof(line) - n, "%08x ", load_word(seg.start + first + i * 4));
        if (n > 180) break;
    }
    if (n > 0) LOGI("CTX %s", line);
}

int scan_pattern(const Segment &seg, uint32_t pattern, const char *name, int limit) {
    int hits = 0;
    for (size_t off = 0; off + 4 <= seg.size; off += 4) {
        if (load_word(seg.start + off) == pattern) {
            LOGI("MATCH %s path=%s base=%p off=0x%zx", name, seg.path, (void *)seg.base, off);
            if (++hits >= limit) break;
        }
    }
    return hits;
}

void scan_sequence(const Segment &seg, const uint32_t *seq, size_t count, const char *name) {
    for (size_t off = 0; off + count * 4 <= seg.size; off += 4) {
        bool ok = true;
        for (size_t i = 0; i < count; ++i) {
            if (load_word(seg.start + off + i * 4) != seq[i]) {
                ok = false;
                break;
            }
        }
        if (ok) log_context(seg, off, name);
    }
}

int scan_cb(struct dl_phdr_info *info, size_t, void *) {
    const char *path = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "main";
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
        const uint8_t *start = reinterpret_cast<const uint8_t *>(info->dlpi_addr + ph.p_vaddr);
        size_t size = static_cast<size_t>(ph.p_memsz);
        if (!start || size < 32) continue;
        if (is_own_module(path)) continue;
        Segment seg{path, static_cast<uintptr_t>(info->dlpi_addr), start, size};

        int hits = 0;
        hits += scan_pattern(seg, kCap, "cap", 8);
        hits += scan_pattern(seg, kHandler0, "handler0", 8);
        hits += scan_pattern(seg, kLegacy0, "legacy0", 8);
        hits += scan_pattern(seg, kLegacy1, "legacy1", 8);
        if (hits > 0) LOGI("SEG path=%s base=%p size=0x%zx hits=%d", path, (void *)seg.base, size, hits);

        const uint32_t handler_seq[] = {kHandler0, kHandler1, kHandler2, kHandler3, kHandler4};
        scan_sequence(seg, handler_seq, 5, "HANDLER5");
        const uint32_t legacy_seq[] = {kLegacy0, kLegacy1};
        scan_sequence(seg, legacy_seq, 2, "LEGACY2");
    }
    return 0;
}

// Best-effort report upload; bounded so launcher startup is never blocked long.
void send_report() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        LOGI("sink socket failed errno=%d", errno);
        return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kSinkPort);
    inet_pton(AF_INET, kSinkHost, &addr.sin_addr);

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (rc != 0 && errno != EINPROGRESS) {
        LOGI("sink connect failed errno=%d", errno);
        close(fd);
        return;
    }
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    timeval tv{0, 300000};
    rc = select(fd + 1, nullptr, &wfds, nullptr, &tv);
    if (rc <= 0) {
        LOGI("sink connect timeout rc=%d errno=%d", rc, errno);
        close(fd);
        return;
    }
    size_t sent = 0;
    while (sent < g_report.size()) {
        ssize_t n = send(fd, g_report.data() + sent, g_report.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
    LOGI("sink sent=%zu/%zu", sent, g_report.size());
    close(fd);
}

// onLoad runs before specialization, so wait for the process to become the
// launcher and to map its native libraries, then scan from a background thread.
void watcher() {
    for (int i = 0; i < 50; ++i) {
        if (self_cmdline().find("com.miui.home") != std::string::npos) break;
        usleep(200000);
    }
    if (self_cmdline().find("com.miui.home") == std::string::npos) return;
    LOGI("watch target pid=%d", getpid());

    for (int i = 0; i < 40; ++i) {
        usleep(200000);
        if (maps_have_launcher_lib()) break;
    }
    LOGI("watch scan begin pid=%d libs=%d", getpid(), maps_have_launcher_lib() ? 1 : 0);
    dl_iterate_phdr(scan_cb, nullptr);
    LOGI("scan done pid=%d", getpid());
    send_report();
}

class ProbeModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
        LOGI("onLoad v7 pid=%d", getpid());
        std::thread(watcher).detach();
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        if (!env_ || !args) return;
        const char *name = nullptr;
        if (args->nice_name) name = env_->GetStringUTFChars(args->nice_name, nullptr);
        if (name) {
            g_pkg = name;
            env_->ReleaseStringUTFChars(args->nice_name, name);
        }
        if (g_pkg == "com.miui.home") LOGI("pre target pid=%d", getpid());
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *args) override {
        (void)args;
        const std::string cmd = self_cmdline();
        if (cmd.find("com.miui.home") == std::string::npos) return;

        LOGI("post target cmd=%s pid=%d", cmd.c_str(), getpid());
        dl_iterate_phdr(scan_cb, nullptr);
        LOGI("scan done pid=%d", getpid());
        send_report();
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
};

} // namespace

REGISTER_ZYGISK_MODULE(ProbeModule)
