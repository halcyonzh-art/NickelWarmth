// NickelWarmth v0 -- OBSERVE-ONLY diagnostic build.
//
// What this build does (and nothing else):
//   * installs an app-wide Qt event filter that only WATCHES touch input (it never
//     consumes or alters an event, and it never changes any device setting);
//   * for swipes that start in the outer 15% of the screen on the left or right,
//     it logs where the swipe started/ended and which Nickel widgets were under the
//     finger (so v1 can be written against facts, not guesses);
//   * ~15 s after start it does a one-time, READ-ONLY look at the backlight/led
//     sysfs entries to find out how this exact device exposes the warm-light control.
//
// Everything is written to /mnt/onboard/.adds/nickelwarmth/log.txt (and to syslog via
// nh_log). The mod is built on NickelHook, so it has NickelHook's failsafe, and it adds
// its own boot guard: if Nickel dies 3 times in a row soon after start, the mod
// disables itself.
//
// Layout of the event-filter code follows the same approach as NickelDissolve's
// gesture.cc (screen coordinates, observe only, ReadingView tracking).

#include <QApplication>
#include <QCoreApplication>
#include <QDesktopWidget>
#include <QEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QRect>
#include <QThread>
#include <QTimerEvent>
#include <QTouchEvent>
#include <QWidget>

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <NickelHook.h>

#ifndef NH_VERSION
#define NH_VERSION "dev"
#endif

#define NW_DIR "/mnt/onboard/.adds/nickelwarmth"
#define NW_LOG NW_DIR "/log.txt"
#define NW_GUARD NW_DIR "/boot-guard"
#define NW_SAFETY NW_DIR "/disabled-by-safety"
#define NW_DISABLE NW_DIR "/disable"

// Edge band that counts as "left edge" / "right edge", in percent of the screen width.
#define NW_EDGE_PCT 15
// Boot guard: this many consecutive unstable starts disable the mod.
#define NW_GUARD_MAX 3
// A start counts as stable after this many ms of uptime, or this many finished gestures.
#define NW_STABLE_MS 120000LL
#define NW_STABLE_GESTURES 5
// Limits so the log can never grow large.
#define NW_LOG_MAX_LINES 700
#define NW_LOG_MAX_BYTES (256 * 1024)
#define NW_MAX_GESTURE_REPORTS 80

// ---- small helpers ------------------------------------------------------------------

static long long nw_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + (long long)ts.tv_nsec / 1000000LL;
}

static int nw_log_lines = 0;

static void nw_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void nw_log(const char *fmt, ...) {
    if (nw_log_lines >= NW_LOG_MAX_LINES)
        return;
    nw_log_lines++;

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = '\0';

    nh_log("%s", msg);

    struct stat st;
    if (stat(NW_LOG, &st) == 0 && st.st_size > NW_LOG_MAX_BYTES)
        return;
    FILE *f = fopen(NW_LOG, "a");
    if (!f)
        return;
    fprintf(f, "%s\n", msg);
    fclose(f);   // never keep a handle on /mnt/onboard open
}

static int nw_guard_read(void) {
    FILE *f = fopen(NW_GUARD, "r");
    if (!f)
        return 0;
    int n = 0;
    if (fscanf(f, "%d", &n) != 1)
        n = 0;
    fclose(f);
    return n < 0 ? 0 : n;
}

static void nw_guard_write(int n) {
    FILE *f = fopen(NW_GUARD, "w");
    if (!f)
        return;
    fprintf(f, "%d\n", n);
    fclose(f);
}

static bool nw_exists(const char *p) {
    return access(p, F_OK) == 0;
}

// ---- read-only device probe ---------------------------------------------------------

static void nw_read_attr(const char *dir, const char *attr) {
    char path[400];
    snprintf(path, sizeof(path), "%s/%s", dir, attr);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    for (char *p = buf; *p; ++p)
        if (*p == '\n' || *p == '\r')
            *p = ' ';
    nw_log("    %s = %s", attr, buf);
}

// Only these attribute names are ever read; nothing is ever written.
static const char *const NW_ATTRS[] = {
    "brightness", "max_brightness", "actual_brightness", "color", "colour",
    "color_temp", "temperature", "warmth", "mixer", "bl_power", "type", "mode",
    nullptr,
};

static void nw_probe_class(const char *cls) {
    char base[128];
    snprintf(base, sizeof(base), "/sys/class/%s", cls);
    DIR *d = opendir(base);
    if (!d) {
        nw_log("probe: %s: not present", base);
        return;
    }
    int entries = 0;
    struct dirent *e;
    while ((e = readdir(d)) && entries < 40) {
        if (e->d_name[0] == '.')
            continue;
        entries++;
        char dir[320];
        snprintf(dir, sizeof(dir), "%s/%s", base, e->d_name);
        nw_log("probe: %s", dir);

        char names[420];
        names[0] = '\0';
        DIR *dd = opendir(dir);
        if (dd) {
            struct dirent *fe;
            while ((fe = readdir(dd))) {
                if (fe->d_name[0] == '.')
                    continue;
                if (strlen(names) + strlen(fe->d_name) + 2 < sizeof(names)) {
                    strcat(names, fe->d_name);
                    strcat(names, " ");
                }
            }
            closedir(dd);
        }
        nw_log("    files: %s", names);
        for (int i = 0; NW_ATTRS[i]; i++)
            nw_read_attr(dir, NW_ATTRS[i]);
    }
    closedir(d);
}

static int nw_scan_budget = 5000;
static int nw_scan_hits = 0;

static bool nw_name_interesting_file(const char *n) {
    return !strcmp(n, "color") || !strcmp(n, "colour") || !strcmp(n, "mixer") ||
           !strcmp(n, "warmth") || !strcmp(n, "color_temp") || !strcmp(n, "temperature");
}

static bool nw_name_interesting_dir(const char *n) {
    return strstr(n, "light") || strstr(n, "lm36") || strstr(n, "aw99") ||
           strstr(n, "msp430") || strstr(n, "backlight") || strstr(n, "frontlight") ||
           strstr(n, "ntx");
}

// Bounded, read-only walk of real directories (symlinks are not followed).
static void nw_scan(const char *dir, int depth) {
    if (depth > 6 || nw_scan_budget <= 0)
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) && nw_scan_budget > 0) {
        if (e->d_name[0] == '.')
            continue;
        nw_scan_budget--;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(p, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (nw_scan_hits < 80 && nw_name_interesting_dir(e->d_name)) {
                nw_scan_hits++;
                nw_log("scan: dir %s", p);
            }
            nw_scan(p, depth + 1);
        } else if (S_ISREG(st.st_mode) && nw_name_interesting_file(e->d_name)) {
            if (nw_scan_hits < 80) {
                nw_scan_hits++;
                nw_log("scan: file %s", p);
                nw_read_attr(dir, e->d_name);
            }
        }
    }
    closedir(d);
}

static void nw_probe_all(void) {
    nw_log("=== one-time read-only device probe ===");
    nw_log("probe: /dev/ntx_io %s", nw_exists("/dev/ntx_io") ? "present" : "absent");
    nw_probe_class("backlight");
    nw_probe_class("leds");
    nw_scan("/sys/devices/platform", 0);
    nw_log("=== end of probe ===");
}

// ---- widget chain under a point -----------------------------------------------------

static void nw_widget_chain(int x, int y, char *out, size_t n) {
    out[0] = '\0';
    QWidget *w = QApplication::widgetAt(x, y);
    for (int depth = 0; w && depth < 8; depth++, w = w->parentWidget()) {
        const QMetaObject *mo = w->metaObject();
        const char *cn = mo ? mo->className() : "?";
        size_t len = strlen(out);
        size_t need = strlen(cn) + (len ? 3 : 0) + 1;
        if (len + need >= n)
            break;
        if (len)
            strcat(out, " < ");
        strcat(out, cn);
    }
    if (!out[0])
        snprintf(out, n, "(no widget)");
}

// ---- the observer -------------------------------------------------------------------

struct NwTrack {
    bool down;
    bool edgeL, edgeR;
    int sx, sy, lx, ly;
    long long t0;
    char chain[192];
};

namespace {

class NwFilter : public QObject {
public:
    NwFilter()
        : QObject(0), m_reports(0), m_gestures(0), m_probeDone(false), m_stable(false),
          m_readerOpen(false), m_readerLogs(0), m_tInit(nw_ms()) {
        memset(m_tr, 0, sizeof(m_tr));
        startTimer(15000);
    }

    virtual bool eventFilter(QObject *obj, QEvent *ev) {
        switch (ev->type()) {
        // Screen (global) coordinates only: widget-local ones jump between nested widgets.
        case QEvent::MouseButtonPress: {
            const QMouseEvent *me = static_cast<QMouseEvent *>(ev);
            press(0, me->globalX(), me->globalY());
            break;
        }
        case QEvent::MouseMove: {
            const QMouseEvent *me = static_cast<QMouseEvent *>(ev);
            move(0, me->globalX(), me->globalY());
            break;
        }
        case QEvent::MouseButtonRelease: {
            const QMouseEvent *me = static_cast<QMouseEvent *>(ev);
            release(0, me->globalX(), me->globalY());
            break;
        }
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd: {
            const QTouchEvent *te = static_cast<QTouchEvent *>(ev);
            if (te->touchPoints().isEmpty())
                break;
            const QPointF p = te->touchPoints().first().screenPos();
            if (ev->type() == QEvent::TouchBegin)
                press(1, (int)p.x(), (int)p.y());
            else if (ev->type() == QEvent::TouchUpdate)
                move(1, (int)p.x(), (int)p.y());
            else
                release(1, (int)p.x(), (int)p.y());
            break;
        }
        case QEvent::Show:
        case QEvent::Hide: {
            const QMetaObject *mo = obj ? obj->metaObject() : 0;
            const char *cls = mo ? mo->className() : "";
            if (!strcmp(cls, "ReadingView")) {
                m_readerOpen = (ev->type() == QEvent::Show);
                if (m_readerLogs < 20) {
                    m_readerLogs++;
                    nw_log("reader: ReadingView %s", m_readerOpen ? "shown" : "hidden");
                }
            }
            break;
        }
        default:
            break;
        }
        return QObject::eventFilter(obj, ev);   // observe only; never consume
    }

protected:
    virtual void timerEvent(QTimerEvent *e) {
        if (!m_probeDone) {
            m_probeDone = true;
            QRect g = QApplication::desktop()->screenGeometry();
            nw_log("screen: %dx%d", g.width(), g.height());
            nw_probe_all();
        }
        if (!m_stable && (nw_ms() - m_tInit >= NW_STABLE_MS || m_gestures >= NW_STABLE_GESTURES)) {
            m_stable = true;
            nw_guard_write(0);
            nw_log("stable start reached; boot guard reset");
        }
        if (m_probeDone && m_stable)
            killTimer(e->timerId());
    }

private:
    int screenWidth() const {
        return QApplication::desktop()->screenGeometry().width();
    }

    void press(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (t.down && t.sx == x && t.sy == y)
            return;   // the same press, seen again as it propagates to a parent widget
        t.down = true;
        t.sx = t.lx = x;
        t.sy = t.ly = y;
        t.t0 = nw_ms();
        t.chain[0] = '\0';
        const int w = screenWidth();
        t.edgeL = w > 0 && x < w * NW_EDGE_PCT / 100;
        t.edgeR = w > 0 && x > w * (100 - NW_EDGE_PCT) / 100;
        if (t.edgeL || t.edgeR)
            nw_widget_chain(x, y, t.chain, sizeof(t.chain));
    }

    void move(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (!t.down)
            return;
        t.lx = x;
        t.ly = y;
    }

    void release(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (!t.down)
            return;
        t.down = false;
        t.lx = x;
        t.ly = y;
        m_gestures++;
        if (!(t.edgeL || t.edgeR) || m_reports >= NW_MAX_GESTURE_REPORTS)
            return;
        m_reports++;
        const QWidget *aw = QApplication::activeWindow();
        const char *awc = (aw && aw->metaObject()) ? aw->metaObject()->className() : "(none)";
        nw_log("gesture[%s] %s edge: start=(%d,%d) end=(%d,%d) dx=%d dy=%d dur=%lldms screenW=%d reader=%d",
               src == 0 ? "mouse" : "touch", t.edgeL ? "LEFT" : "RIGHT", t.sx, t.sy, x, y,
               x - t.sx, y - t.sy, nw_ms() - t.t0, screenWidth(), m_readerOpen ? 1 : 0);
        nw_log("    under finger: %s", t.chain);
        nw_log("    active window: %s", awc);
    }

    NwTrack m_tr[2];
    int m_reports;
    int m_gestures;
    bool m_probeDone;
    bool m_stable;
    bool m_readerOpen;
    int m_readerLogs;
    long long m_tInit;
};

} // namespace

// ---- NickelHook wiring --------------------------------------------------------------

static int nw_init() {
    mkdir("/mnt/onboard/.adds", 0755);
    mkdir(NW_DIR, 0755);

    if (nw_exists(NW_DISABLE) || nw_exists(NW_SAFETY)) {
        nh_log("disabled by marker file; staying inactive");
        return 0;
    }

    const int starts = nw_guard_read();
    if (starts >= NW_GUARD_MAX) {
        FILE *f = fopen(NW_SAFETY, "w");
        if (f) {
            fputs("NickelWarmth disabled itself after repeated unstable starts.\n"
                  "Delete this file to re-enable it.\n", f);
            fclose(f);
        }
        nw_log("boot guard: %d unstable starts in a row; disabling NickelWarmth", starts);
        return 0;
    }
    nw_guard_write(starts + 1);

    QCoreApplication *app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread() || !qobject_cast<QApplication *>(app)) {
        nw_log("startup: no QApplication on the main thread yet; staying inactive this boot");
        nw_guard_write(starts);
        return 0;
    }

    nw_log("startup: NickelWarmth v0 (observe-only) %s, Qt %s, boot-guard count %d",
           NH_VERSION, qVersion(), starts + 1);
    app->installEventFilter(new NwFilter());   // no parent: lives as long as the app
    nw_log("startup: observer installed; it only watches input and never changes any setting");
    return 0;
}

static bool nw_del(const char *p) {
    return access(p, F_OK) != 0 ? true : nh_delete_file(p);
}

static bool nw_uninstall() {
    nh_log("uninstall: removing NickelWarmth files");
    bool ok = true;
    ok = nw_del(NW_LOG) && ok;
    ok = nw_del(NW_GUARD) && ok;
    ok = nw_del(NW_SAFETY) && ok;
    ok = nw_del(NW_DISABLE) && ok;
    ok = nw_del(NW_DIR "/uninstall") && ok;
    ok = nw_del(NW_DIR "/uninstall-now") && ok;
    if (access(NW_DIR, F_OK) == 0)
        ok = nh_delete_dir(NW_DIR) && ok;
    return ok;
}

static struct nh_info NickelWarmthInfo = {
    .name            = "NickelWarmth",
    .desc            = "Observe-only diagnostic for a right-edge warm-light swipe (v0).",
    .uninstall_flag  = NW_DIR "/uninstall-now",   // create this file to uninstall at next boot
    .uninstall_xflag = NW_DIR "/uninstall",       // deleting this file also uninstalls
    .failsafe_delay  = 30,
};

static struct nh_hook NickelWarmthHook[] = {
    {0},
};

static struct nh_dlsym NickelWarmthDlsym[] = {
    {0},
};

NickelHook(
    .init      = &nw_init,
    .info      = &NickelWarmthInfo,
    .hook      = NickelWarmthHook,
    .dlsym     = NickelWarmthDlsym,
    .uninstall = &nw_uninstall,
)
