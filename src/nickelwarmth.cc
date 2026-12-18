// NickelWarmth v0.2 -- OBSERVE-ONLY diagnostic build.
//
// What this build does (and nothing else):
//   * installs an app-wide Qt event filter that only WATCHES input (it never consumes
//     or alters an event, and it never changes any device setting);
//   * logs edge swipes (start/end, widgets under the finger);
//   * logs what the top-centre header area of the reader looks like while Nickel's own
//     brightness swipe is active (widget classes + text), so the native indicator can be
//     reproduced faithfully;
//   * for the first 20 minutes after start, logs changes of the front-light values
//     (sysfs, read-only) and of the light-related keys in Kobo eReader.conf (read-only),
//     so the exact mapping between Nickel's warmth slider and the hardware is known.
//
// Everything goes to /mnt/onboard/.adds/nickelwarmth/log.txt (and syslog via nh_log).
// Built on NickelHook (failsafe) plus an own boot guard: 3 unstable starts in a row
// disable the mod.

#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QDesktopWidget>
#include <QEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QRect>
#include <QString>
#include <QThread>
#include <QTimerEvent>
#include <QTouchEvent>
#include <QVariant>
#include <QWidget>

#include <ctype.h>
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

#define NW_VER "v0.2"
#define NW_DIR "/mnt/onboard/.adds/nickelwarmth"
#define NW_LOG NW_DIR "/log.txt"
#define NW_GUARD NW_DIR "/boot-guard"
#define NW_SAFETY NW_DIR "/disabled-by-safety"
#define NW_DISABLE NW_DIR "/disable"

#define NW_BL "/sys/class/backlight"
#define NW_CONF "/mnt/onboard/.kobo/Kobo/Kobo eReader.conf"

#define NW_EDGE_PCT 15
#define NW_GUARD_MAX 3
#define NW_STABLE_MS 120000LL
#define NW_STABLE_GESTURES 5
#define NW_POLL_TICKS 1200          // 1 tick = 1 s; value/conf polling stops after 20 min
#define NW_PROBE_TICK 15
#define NW_LOG_MAX_LINES 3000
#define NW_LOG_MAX_BYTES (512 * 1024)
#define NW_MAX_GESTURE_REPORTS 80
#define NW_MAX_SAMPLES 300
#define NW_MAX_WIDGET_EVENTS 200
#define NW_WINDOW_MS 4000LL         // after an edge gesture, keep watching the header this long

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

    char msg[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = '\0';

    nh_log("%.200s", msg);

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

static bool nw_read_int(const char *path, int *out) {
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    int v = 0;
    const bool ok = fscanf(f, "%d", &v) == 1;
    fclose(f);
    if (ok)
        *out = v;
    return ok;
}

static bool nw_ci_contains(const char *hay, const char *needle) {
    const size_t nl = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == needle[i])
            i++;
        if (i == nl)
            return true;
    }
    return false;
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
    "brightness", "max_brightness", "actual_brightness", "color", "max_color", "op_mode",
    "percent", "curr", "colour", "color_temp", "temperature", "warmth", "mixer",
    "bl_power", "type", "mode", nullptr,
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
        char dir[400];
        snprintf(dir, sizeof(dir), "%s/%.200s", base, e->d_name);
        nw_log("probe: %s", dir);
        for (int i = 0; NW_ATTRS[i]; i++)
            nw_read_attr(dir, NW_ATTRS[i]);
    }
    closedir(d);
}

static void nw_probe_all(void) {
    nw_log("=== one-time read-only device probe ===");
    nw_probe_class("backlight");
    nw_log("=== end of probe ===");
}

// ---- Kobo eReader.conf: light-related keys only (read-only) --------------------------

static bool nw_key_interesting(const char *k) {
    return nw_ci_contains(k, "light") || nw_ci_contains(k, "color") ||
           nw_ci_contains(k, "bright") || nw_ci_contains(k, "warm") ||
           nw_ci_contains(k, "comfort") || nw_ci_contains(k, "natural") ||
           nw_ci_contains(k, "temperature");
}

static void nw_conf_scan(char *out, size_t n) {
    out[0] = '\0';
    FILE *f = fopen(NW_CONF, "r");
    if (!f)
        return;
    char line[512];
    char section[64] = "";
    size_t used = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
            line[--l] = '\0';
        if (line[0] == '[') {
            snprintf(section, sizeof(section), "%s", line);
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        if (!nw_key_interesting(line))
            continue;
        const int w = snprintf(out + used, n - used, "%s %.80s=%.60s\n", section, line, eq + 1);
        if (w < 0 || (size_t)w >= n - used)
            break;
        used += (size_t)w;
    }
    fclose(f);
}

// ---- widget helpers -----------------------------------------------------------------

static void nw_widget_text(QWidget *w, char *out, size_t n) {
    out[0] = '\0';
    if (!w)
        return;
    const QVariant v = w->property("text");
    if (!v.isValid())
        return;
    QString s = v.toString();
    if (s.isEmpty())
        return;
    s.replace(QLatin1Char('\n'), QLatin1Char(' '));
    const QByteArray b = s.left(40).toUtf8();
    snprintf(out, n, "%s", b.constData());
}

// "A < B < C" for up to `max` ancestors; also returns the first non-empty text found.
static void nw_chain_of(QWidget *w, int max, char *out, size_t n, char *text, size_t tn) {
    out[0] = '\0';
    text[0] = '\0';
    for (int depth = 0; w && depth < max; depth++, w = w->parentWidget()) {
        const QMetaObject *mo = w->metaObject();
        const char *cn = mo ? mo->className() : "?";
        const size_t len = strlen(out);
        const size_t need = strlen(cn) + (len ? 3 : 0) + 1;
        if (len + need < n) {
            if (len)
                strcat(out, " < ");
            strcat(out, cn);
        }
        if (!text[0])
            nw_widget_text(w, text, tn);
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
          m_readerOpen(false), m_readerLogs(0), m_ticks(0), m_samples(0), m_widgetEvents(0),
          m_tInit(nw_ms()), m_windowUntil(0), m_lastSampleMs(0) {
        memset(m_tr, 0, sizeof(m_tr));
        m_lastValues[0] = '\0';
        m_lastConf[0] = '\0';
        m_lastSample[0] = '\0';
        startTimer(1000);
    }

    virtual bool eventFilter(QObject *obj, QEvent *ev) {
        switch (ev->type()) {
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
            if (m_readerOpen && nw_ms() < m_windowUntil && m_widgetEvents < NW_MAX_WIDGET_EVENTS)
                logWidgetEvent(obj, ev->type() == QEvent::Show);
            break;
        }
        default:
            break;
        }
        return QObject::eventFilter(obj, ev);   // observe only; never consume
    }

protected:
    virtual void timerEvent(QTimerEvent *e) {
        m_ticks++;
        if (m_ticks == NW_PROBE_TICK && !m_probeDone) {
            m_probeDone = true;
            const QRect g = QApplication::desktop()->screenGeometry();
            nw_log("screen: %dx%d", g.width(), g.height());
            nw_probe_all();
        }
        if (!m_stable && (nw_ms() - m_tInit >= NW_STABLE_MS || m_gestures >= NW_STABLE_GESTURES)) {
            m_stable = true;
            nw_guard_write(0);
            nw_log("stable start reached; boot guard reset");
        }
        if (m_ticks <= NW_POLL_TICKS) {
            pollValues();
            if (m_ticks % 5 == 1)
                pollConf();
        }
        if (m_readerOpen && nw_ms() < m_windowUntil)
            sampleHeader("tick");
        if (m_ticks >= NW_POLL_TICKS && m_probeDone && m_stable)
            killTimer(e->timerId());
    }

private:
    int screenWidth() const {
        return QApplication::desktop()->screenGeometry().width();
    }

    void pollValues() {
        int color = -1, bright = -1, la = -1, lb = -1, msp = -1;
        nw_read_int(NW_BL "/lm3630a_led/color", &color);
        nw_read_int(NW_BL "/lm3630a_led/brightness", &bright);
        nw_read_int(NW_BL "/lm3630a_leda/brightness", &la);
        nw_read_int(NW_BL "/lm3630a_ledb/brightness", &lb);
        nw_read_int(NW_BL "/mxc_msp430.0/actual_brightness", &msp);
        char line[200];
        snprintf(line, sizeof(line), "color=%d brightness=%d leda=%d ledb=%d msp_actual=%d",
                 color, bright, la, lb, msp);
        if (strcmp(line, m_lastValues) != 0) {
            snprintf(m_lastValues, sizeof(m_lastValues), "%s", line);
            nw_log("[+%llds] values: %s", (nw_ms() - m_tInit) / 1000, line);
        }
    }

    void pollConf() {
        char cur[2048];
        nw_conf_scan(cur, sizeof(cur));
        if (strcmp(cur, m_lastConf) == 0)
            return;
        snprintf(m_lastConf, sizeof(m_lastConf), "%s", cur);
        nw_log("[+%llds] conf (light-related keys) changed:", (nw_ms() - m_tInit) / 1000);
        char *p = cur;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl)
                *nl = '\0';
            nw_log("    %s", p);
            if (!nl)
                break;
            p = nl + 1;
        }
    }

    // What is at the top centre of the screen (where the chapter info / brightness
    // indicator lives)? Logged only when it changes.
    void sampleHeader(const char *why) {
        if (m_samples >= NW_MAX_SAMPLES)
            return;
        const int w = screenWidth();
        if (w <= 0)
            return;
        char all[420];
        all[0] = '\0';
        static const int ys[] = {20, 45, 70};
        for (int i = 0; i < 3; i++) {
            char chain[120], text[64], part[220];
            nw_chain_of(QApplication::widgetAt(w / 2, ys[i]), 3, chain, sizeof(chain), text, sizeof(text));
            snprintf(part, sizeof(part), "%sy%d: %s [text='%s']", i ? " | " : "", ys[i], chain, text);
            if (strlen(all) + strlen(part) < sizeof(all))
                strcat(all, part);
        }
        if (strcmp(all, m_lastSample) == 0)
            return;
        snprintf(m_lastSample, sizeof(m_lastSample), "%s", all);
        m_samples++;
        nw_log("[+%llds] header(%s): %s", (nw_ms() - m_tInit) / 1000, why, all);
    }

    void logWidgetEvent(QObject *obj, bool shown) {
        QWidget *w = qobject_cast<QWidget *>(obj);
        if (!w)
            return;
        char chain[160], text[64];
        nw_chain_of(w, 4, chain, sizeof(chain), text, sizeof(text));
        const QRect g = w->geometry();
        m_widgetEvents++;
        nw_log("[+%llds] widget %s: %s%s geom=(%d,%d %dx%d) text='%s'",
               (nw_ms() - m_tInit) / 1000, shown ? "SHOWN" : "HIDDEN", chain,
               w->isWindow() ? " (top-level window)" : "", g.x(), g.y(), g.width(), g.height(), text);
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
        if (t.edgeL || t.edgeR) {
            char text[8];
            nw_chain_of(QApplication::widgetAt(x, y), 8, t.chain, sizeof(t.chain), text, sizeof(text));
            m_windowUntil = nw_ms() + NW_WINDOW_MS;
            if (m_readerOpen)
                sampleHeader(t.edgeL ? "press-left" : "press-right");
        }
    }

    void move(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (!t.down)
            return;
        t.lx = x;
        t.ly = y;
        if ((t.edgeL || t.edgeR) && m_readerOpen) {
            const long long now = nw_ms();
            m_windowUntil = now + NW_WINDOW_MS;
            if (now - m_lastSampleMs >= 250) {
                m_lastSampleMs = now;
                sampleHeader(t.edgeL ? "move-left" : "move-right");
            }
        }
    }

    void release(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (!t.down)
            return;
        t.down = false;
        t.lx = x;
        t.ly = y;
        m_gestures++;
        if (!(t.edgeL || t.edgeR))
            return;
        m_windowUntil = nw_ms() + NW_WINDOW_MS;
        if (m_reports >= NW_MAX_GESTURE_REPORTS)
            return;
        m_reports++;
        nw_log("gesture[%s] %s edge: start=(%d,%d) end=(%d,%d) dx=%d dy=%d dur=%lldms reader=%d",
               src == 0 ? "mouse" : "touch", t.edgeL ? "LEFT" : "RIGHT", t.sx, t.sy, x, y,
               x - t.sx, y - t.sy, nw_ms() - t.t0, m_readerOpen ? 1 : 0);
        nw_log("    under finger: %s", t.chain);
    }

    NwTrack m_tr[2];
    int m_reports;
    int m_gestures;
    bool m_probeDone;
    bool m_stable;
    bool m_readerOpen;
    int m_readerLogs;
    int m_ticks;
    int m_samples;
    int m_widgetEvents;
    long long m_tInit;
    long long m_windowUntil;
    long long m_lastSampleMs;
    char m_lastValues[200];
    char m_lastConf[2048];
    char m_lastSample[420];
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

    nw_log("=== NickelWarmth " NW_VER " (observe-only) %s, Qt %s, boot-guard count %d ===",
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
    .desc            = "Observe-only diagnostic for a right-edge warm-light swipe (v0.2).",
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
