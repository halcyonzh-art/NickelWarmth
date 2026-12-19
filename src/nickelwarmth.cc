// NickelWarmth v0.3 -- DIAGNOSTIC build (observe + opt-in dry-run experiment).
//
// Default behaviour (no experiment flag file):
//   * app-wide Qt event filter that only WATCHES input (never consumes, never alters);
//   * logs edge swipes, the reader header area, front-light values (sysfs, read-only),
//     light-related keys of Kobo eReader.conf (read-only), the Qt meta-object
//     description (signals/slots/properties) of a few Nickel classes, and the names of
//     light-related symbols exported by libnickel (read-only scan of the file).
//
// Opt-in experiment (only if the file .adds/nickelwarmth/experiment exists; works for
// 20 minutes after each start, for at most 300 touches):
//   * touches that start in a narrow strip at the right screen edge, on the book page,
//     are swallowed (Nickel never sees them) -- so its menu does not pop up;
//   * while swiping in the strip, the reader's top-centre label (the same label Nickel
//     uses for "Brightness: NN%") shows a SIMULATED "Warmth: NN%" and is restored after;
//   * NOTHING is written to the front light. This is a dry run of the interaction only.
//
// Everything goes to /mnt/onboard/.adds/nickelwarmth/log.txt (and syslog via nh_log).
// Built on NickelHook (failsafe) plus an own boot guard.

#include <QApplication>
#include <QByteArray>
#include <QList>
#include <QMetaMethod>
#include <QMetaProperty>
#include <QPointer>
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
#include <dlfcn.h>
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

#define NW_VER "v0.3"
#define NW_DIR "/mnt/onboard/.adds/nickelwarmth"
#define NW_LOG NW_DIR "/log.txt"
#define NW_GUARD NW_DIR "/boot-guard"
#define NW_SAFETY NW_DIR "/disabled-by-safety"
#define NW_DISABLE NW_DIR "/disable"
#define NW_EXPERIMENT NW_DIR "/experiment"

#define NW_BL "/sys/class/backlight"
#define NW_CONF "/mnt/onboard/.kobo/Kobo/Kobo eReader.conf"

#define NW_EDGE_PCT 15
#define NW_GUARD_MAX 3
#define NW_STABLE_MS 120000LL
#define NW_STABLE_GESTURES 5
#define NW_POLL_TICKS 1200          // 1 tick = 1 s; polling/experiment stop after 20 min
#define NW_PROBE_TICK 15
#define NW_DUMP_TICK 30
#define NW_SYM_TICK 45
#define NW_LOG_MAX_LINES 4000
#define NW_LOG_MAX_BYTES (768 * 1024)
#define NW_MAX_GESTURE_REPORTS 60
#define NW_MAX_SAMPLES 200
#define NW_MAX_WIDGET_EVENTS 80
#define NW_WINDOW_MS 4000LL
#define NW_STRIP_PX 90              // experiment: width of the right-edge strip
#define NW_STRIP_TOP_PX 100         // experiment: ignore touches starting above this
#define NW_STRIP_BOTTOM_PX 40       // experiment: ignore touches starting this close to the bottom
#define NW_EXP_WINDOW_MS 1200000LL
#define NW_EXP_MAX_SEQ 300
#define NW_META_MAX_LINES 900
#define NW_SYM_MAX 800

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
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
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

static const char *const NW_ATTRS[] = {
    "brightness", "max_brightness", "actual_brightness", "color", "max_color", "op_mode",
    "bl_power", "type", nullptr,
};

static void nw_probe_all(void) {
    nw_log("=== one-time read-only device probe ===");
    const char *base = "/sys/class/backlight";
    DIR *d = opendir(base);
    if (!d) {
        nw_log("probe: %s: not present", base);
        return;
    }
    int entries = 0;
    struct dirent *e;
    while ((e = readdir(d)) && entries < 20) {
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
    nw_log("=== end of probe ===");
}

// ---- Kobo eReader.conf: light-related keys only (read-only) --------------------------

static bool nw_key_interesting(const char *k) {
    return nw_ci_contains(k, "light") || nw_ci_contains(k, "color") ||
           nw_ci_contains(k, "bright") || nw_ci_contains(k, "warm") ||
           nw_ci_contains(k, "comfort") || nw_ci_contains(k, "natural") ||
           nw_ci_contains(k, "temperature") || nw_ci_contains(k, "swipe");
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

// ---- libnickel: names of light-related exported symbols (read-only file scan) --------

static const char *const NW_SYM_KEYS[] = {
    "FrontLight", "Frontlight", "frontlight", "Comfort", "ColorSetting", "Warmth",
    "NaturalLight", "wipeBrightness", "Brightness", "ColorTemp", "GestureReceivingContainer", "ReadingFooter",
    nullptr,
};

static char nw_syms[NW_SYM_MAX][110];
static int nw_nsyms = 0;
static long nw_sym_off = 0;
static bool nw_sym_done = false;

static bool nw_sym_has_key(const char *s) {
    for (int i = 0; NW_SYM_KEYS[i]; i++)
        if (strstr(s, NW_SYM_KEYS[i]))
            return true;
    return false;
}

static void nw_sym_add(const char *s) {
    if (nw_nsyms >= NW_SYM_MAX)
        return;
    for (int i = 0; i < nw_nsyms; i++)
        if (!strcmp(nw_syms[i], s))
            return;
    snprintf(nw_syms[nw_nsyms++], sizeof(nw_syms[0]), "%s", s);
}

static void nw_sym_scan_step(void) {
    if (nw_sym_done)
        return;
    const char *path = "/usr/local/Kobo/libnickel.so.1.0.0";
    if (!nw_exists(path))
        path = "/usr/local/Kobo/libnickel.so.1";
    FILE *f = fopen(path, "rb");
    if (!f) {
        nw_log("symscan: cannot open libnickel");
        nw_sym_done = true;
        return;
    }
    const size_t CH = 2 * 1024 * 1024, OV = 512;
    char *buf = (char *)malloc(CH + OV + 1);
    if (!buf) {
        fclose(f);
        nw_sym_done = true;
        return;
    }
    size_t n = 0;
    if (fseek(f, nw_sym_off, SEEK_SET) == 0)
        n = fread(buf, 1, CH + OV, f);
    fclose(f);

    const size_t lim = n < CH ? n : CH;
    for (size_t i = 0; i + 2 < n && i < lim; i++) {
        if (buf[i] != '_' || buf[i + 1] != 'Z')
            continue;
        size_t j = i;
        while (j < n && (j - i) < 105 && (isalnum((unsigned char)buf[j]) || buf[j] == '_'))
            j++;
        char tmp[110];
        const size_t len = j - i;
        memcpy(tmp, buf + i, len);
        tmp[len] = '\0';
        if (len >= 8 && nw_sym_has_key(tmp))
            nw_sym_add(tmp);
        i = j;
    }
    free(buf);

    if (n < CH + OV) {
        nw_sym_done = true;
        nw_log("=== libnickel symbols matching light/gesture keywords: %d ===", nw_nsyms);
        for (int i = 0; i < nw_nsyms; i++)
            nw_log("sym: %s [dlsym %s]", nw_syms[i], dlsym(RTLD_DEFAULT, nw_syms[i]) ? "ok" : "no");
        nw_log("=== end of symbols ===");
    } else {
        nw_sym_off += (long)CH;
    }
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

static const char *nw_cls(const QObject *o) {
    const QMetaObject *mo = o ? o->metaObject() : 0;
    return mo ? mo->className() : "";
}

static void nw_chain_of(QWidget *w, int max, char *out, size_t n, char *text, size_t tn) {
    out[0] = '\0';
    text[0] = '\0';
    for (int depth = 0; w && depth < max; depth++, w = w->parentWidget()) {
        const char *cn = nw_cls(w);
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

static bool nw_widget_event_interesting(const char *c, bool isWindow) {
    return isWindow || strstr(c, "Popup") || strstr(c, "Toast") || strstr(c, "Light") ||
           strstr(c, "Menu") || strstr(c, "Slider") || strstr(c, "Dialog") ||
           strstr(c, "Banner") || strstr(c, "Overlay") || strstr(c, "QuickAccess");
}

// ---- Qt meta-object introspection (read-only) ----------------------------------------

static int nw_meta_lines = 0;

static bool nw_is_qt_base(const char *c) {
    static const char *const names[] = {
        "QObject", "QWidget", "QFrame", "QLabel", "QAbstractSlider", "QSlider",
        "QAbstractButton", "QPushButton", "QStackedWidget", "QAbstractScrollArea",
        "QMainWindow", "QDialog", "QProgressBar", "QAbstractItemView", nullptr,
    };
    for (int i = 0; names[i]; i++)
        if (!strcmp(c, names[i]))
            return true;
    return false;
}

static bool nw_sig_interesting(const char *s) {
    return nw_ci_contains(s, "bright") || nw_ci_contains(s, "light") || nw_ci_contains(s, "color") ||
           nw_ci_contains(s, "warm") || nw_ci_contains(s, "comfort") || nw_ci_contains(s, "swipe") ||
           nw_ci_contains(s, "gesture") || nw_ci_contains(s, "footer") || nw_ci_contains(s, "percent") ||
           nw_ci_contains(s, "setText") || nw_ci_contains(s, "value");
}

static void nw_meta_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void nw_meta_log(const char *fmt, ...) {
    if (nw_meta_lines >= NW_META_MAX_LINES)
        return;
    nw_meta_lines++;
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    nw_log("%s", msg);
}

static void nw_dump_meta(const QMetaObject *mo, bool filter) {
    for (int d = 0; mo && d < 7; d++, mo = mo->superClass()) {
        const char *cn = mo->className();
        if (nw_is_qt_base(cn)) {
            nw_meta_log("  (base: %s)", cn);
            break;
        }
        nw_meta_log("  class %s (super %s)", cn, mo->superClass() ? mo->superClass()->className() : "-");
        int perClass = 0;
        for (int i = mo->methodOffset(); i < mo->methodCount() && perClass < 120; i++) {
            const QMetaMethod m = mo->method(i);
            const QByteArray sig = m.methodSignature();
            if (filter && !nw_sig_interesting(sig.constData()))
                continue;
            perClass++;
            const char *kind = m.methodType() == QMetaMethod::Signal ? "signal"
                             : m.methodType() == QMetaMethod::Slot ? "slot" : "method";
            nw_meta_log("    %s %s", kind, sig.constData());
        }
        for (int i = mo->propertyOffset(); i < mo->propertyCount() && perClass < 160; i++) {
            const QMetaProperty p = mo->property(i);
            perClass++;
            nw_meta_log("    prop %s : %s%s", p.name(), p.typeName(), p.isWritable() ? "" : " (read-only)");
        }
    }
}

static const char *const NW_META_CLASSES[] = {
    "FrontLightPopup", "ValueDisplaySlider", "TouchSlider", "StatusBarLightIcon",
    "ReadingFooter", "TouchLabel", "GestureReceivingContainer", "ReadingView", nullptr,
};
static const bool NW_META_FILTER[] = {false, false, false, false, false, false, true, true};
static unsigned nw_meta_done_mask = 0;

static void nw_dump_widgets(const char *why) {
    nw_log("=== widgets of interest (%s) ===", why);
    const QList<QWidget *> all = QApplication::allWidgets();
    int shown = 0;
    for (int i = 0; i < all.size() && shown < 40; i++) {
        QWidget *w = all.at(i);
        const char *c = nw_cls(w);
        if (!(strstr(c, "FrontLight") || strstr(c, "Slider") || strstr(c, "LightIcon") ||
              !strcmp(c, "ReadingFooter")))
            continue;
        shown++;
        char chain[140], text[64];
        nw_chain_of(w, 3, chain, sizeof(chain), text, sizeof(text));
        const QRect g = w->geometry();
        const QVariant v = w->property("value"), mn = w->property("minimum"), mx = w->property("maximum");
        nw_log("  %s visible=%d geom=(%d,%d %dx%d) name='%s' text='%s' value=%d min=%d max=%d",
               chain, w->isVisible() ? 1 : 0, g.x(), g.y(), g.width(), g.height(),
               w->objectName().toUtf8().constData(), text,
               v.isValid() ? v.toInt() : -1, mn.isValid() ? mn.toInt() : -1, mx.isValid() ? mx.toInt() : -1);
        if (!strcmp(c, "ReadingFooter")) {
            const QList<QWidget *> kids = w->findChildren<QWidget *>();
            for (int k = 0; k < kids.size() && k < 12; k++) {
                char t2[64];
                nw_widget_text(kids.at(k), t2, sizeof(t2));
                const QRect kg = kids.at(k)->geometry();
                nw_log("      child %s visible=%d geom=(%d,%d %dx%d) text='%s'", nw_cls(kids.at(k)),
                       kids.at(k)->isVisible() ? 1 : 0, kg.x(), kg.y(), kg.width(), kg.height(), t2);
            }
        }
    }
    // texts inside a live front-light popup (to learn Nickel's own wording)
    for (int i = 0; i < all.size(); i++) {
        QWidget *w = all.at(i);
        if (strcmp(nw_cls(w), "FrontLightPopup") != 0)
            continue;
        nw_log("  FrontLightPopup visible=%d; labelled children:", w->isVisible() ? 1 : 0);
        const QList<QWidget *> kids = w->findChildren<QWidget *>();
        int n = 0;
        for (int k = 0; k < kids.size() && n < 40; k++) {
            char t2[64];
            nw_widget_text(kids.at(k), t2, sizeof(t2));
            if (!t2[0])
                continue;
            n++;
            nw_log("      %s text='%s'", nw_cls(kids.at(k)), t2);
        }
    }
    for (int m = 0; NW_META_CLASSES[m]; m++) {
        if (nw_meta_done_mask & (1u << m))
            continue;
        for (int i = 0; i < all.size(); i++) {
            if (strcmp(nw_cls(all.at(i)), NW_META_CLASSES[m]) != 0)
                continue;
            nw_meta_done_mask |= (1u << m);
            nw_meta_log("meta: %s", NW_META_CLASSES[m]);
            nw_dump_meta(all.at(i)->metaObject(), NW_META_FILTER[m]);
            break;
        }
    }
    nw_log("=== end of widgets ===");
}

// ---- the observer -------------------------------------------------------------------

struct NwTrack {
    bool down;
    bool edgeL, edgeR;
    int sx, sy, lx, ly;
    long long t0;
    int updates;
    char chain[192];
};

namespace {

class NwFilter : public QObject {
public:
    NwFilter()
        : QObject(0), m_reports(0), m_gestures(0), m_probeDone(false), m_stable(false),
          m_readerOpen(false), m_readerLogs(0), m_ticks(0), m_samples(0), m_widgetEvents(0),
          m_tInit(nw_ms()), m_windowUntil(0), m_lastSampleMs(0), m_pressMs(0), m_dumpAt(0),
          m_expActive(false), m_expLogged(false), m_swal(false), m_swalCount(0), m_swalX0(0),
          m_swalY0(0), m_swalStartColor(0), m_swalMoved(false), m_swalLastPct(-1),
          m_swalLastLabelMs(0), m_swalLastEvt(0), m_restoreAt(0), m_recvLogs(0) {
        memset(m_tr, 0, sizeof(m_tr));
        m_lastValues[0] = '\0';
        m_lastConf[0] = '\0';
        m_lastSample[0] = '\0';
        m_dumpWhy[0] = '\0';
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
            const int x = (int)p.x(), y = (int)p.y();
            bool consume = false;
            if (ev->type() == QEvent::TouchBegin) {
                press(1, x, y);
                if (m_recvLogs < 30 && m_tr[1].edgeR) {
                    m_recvLogs++;
                    nw_log("recv: TouchBegin right-edge delivered to %s (spontaneous=%d)",
                           nw_cls(obj), ev->spontaneous() ? 1 : 0);
                }
                consume = swallowBegin(x, y, te->touchPoints().size());
            } else if (ev->type() == QEvent::TouchUpdate) {
                move(1, x, y);
                consume = m_swal && swallowUpdate(x, y);
            } else {
                release(1, x, y);
                consume = m_swal && swallowEnd(x, y);
            }
            if (consume)
                return true;
            break;
        }
        case QEvent::Show:
        case QEvent::Hide: {
            const char *cls = nw_cls(obj);
            const bool shown = ev->type() == QEvent::Show;
            if (!strcmp(cls, "ReadingView")) {
                m_readerOpen = shown;
                if (m_readerLogs < 20) {
                    m_readerLogs++;
                    nw_log("reader: ReadingView %s", shown ? "shown" : "hidden");
                }
                if (!shown)
                    m_swal = false;
            }
            if (!strcmp(cls, "FrontLightPopup")) {
                m_dumpAt = nw_ms() + 800;
                snprintf(m_dumpWhy, sizeof(m_dumpWhy), "front-light popup %s", shown ? "shown" : "hidden");
            }
            if (m_readerOpen && nw_ms() < m_windowUntil && m_widgetEvents < NW_MAX_WIDGET_EVENTS) {
                QWidget *w = qobject_cast<QWidget *>(obj);
                if (w && nw_widget_event_interesting(cls, w->isWindow()))
                    logWidgetEvent(w, shown);
            }
            break;
        }
        default:
            break;
        }
        return QObject::eventFilter(obj, ev);   // default: observe only, never consume
    }

protected:
    virtual void timerEvent(QTimerEvent *e) {
        m_ticks++;
        const long long now = nw_ms();

        if (m_ticks == NW_PROBE_TICK && !m_probeDone) {
            m_probeDone = true;
            const QRect g = QApplication::desktop()->screenGeometry();
            nw_log("screen: %dx%d", g.width(), g.height());
            nw_probe_all();
        }
        if (!m_stable && (now - m_tInit >= NW_STABLE_MS || m_gestures >= NW_STABLE_GESTURES)) {
            m_stable = true;
            nw_guard_write(0);
            nw_log("stable start reached; boot guard reset");
        }
        if (m_ticks <= NW_POLL_TICKS) {
            pollValues();
            if (m_ticks % 5 == 1)
                pollConf();
        }
        if (m_readerOpen && now < m_windowUntil)
            sampleHeader("tick");

        // experiment flag (only for the first 20 minutes)
        const bool exp = nw_exists(NW_EXPERIMENT) && (now - m_tInit < NW_EXP_WINDOW_MS) &&
                         m_swalCount < NW_EXP_MAX_SEQ;
        if (exp != m_expActive || !m_expLogged) {
            m_expActive = exp;
            m_expLogged = true;
            nw_log("[+%llds] experiment (strip swallow + simulated label): %s",
                   (now - m_tInit) / 1000, exp ? "ACTIVE" : "off");
        }
        if (m_swal && now - m_swalLastEvt > 8000) {
            m_swal = false;
            nw_log("experiment: swallowed touch had no end event for 8 s; reset");
        }
        if (m_restoreAt && now >= m_restoreAt)
            restoreLabel();

        if (m_ticks == NW_DUMP_TICK) {
            m_dumpAt = now;
            snprintf(m_dumpWhy, sizeof(m_dumpWhy), "initial");
        }
        if (m_dumpAt && now >= m_dumpAt) {
            m_dumpAt = 0;
            nw_dump_widgets(m_dumpWhy);
        }
        if (m_ticks >= NW_SYM_TICK && !nw_sym_done)
            nw_sym_scan_step();

        if (m_ticks >= NW_POLL_TICKS && m_probeDone && m_stable && nw_sym_done) {
            m_expActive = false;
            killTimer(e->timerId());
        }
    }

private:
    int screenWidth() const {
        return QApplication::desktop()->screenGeometry().width();
    }
    int screenHeight() const {
        return QApplication::desktop()->screenGeometry().height();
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

    void sampleHeader(const char *why) {
        if (m_samples >= NW_MAX_SAMPLES)
            return;
        const int w = screenWidth();
        if (w <= 0)
            return;
        char chain[120], text[64];
        nw_chain_of(QApplication::widgetAt(w / 2, 45), 3, chain, sizeof(chain), text, sizeof(text));
        char all[240];
        snprintf(all, sizeof(all), "%s [text='%s']", chain, text);
        if (strcmp(all, m_lastSample) == 0)
            return;
        snprintf(m_lastSample, sizeof(m_lastSample), "%s", all);
        m_samples++;
        nw_log("[+%llds] header(%s): %s", (nw_ms() - m_tInit) / 1000, why, all);
    }

    void logWidgetEvent(QWidget *w, bool shown) {
        char chain[160], text[64];
        nw_chain_of(w, 4, chain, sizeof(chain), text, sizeof(text));
        const QRect g = w->geometry();
        m_widgetEvents++;
        nw_log("[+%llds] widget %s: %s%s geom=(%d,%d %dx%d) text='%s' (%lldms after last press)",
               (nw_ms() - m_tInit) / 1000, shown ? "SHOWN" : "HIDDEN", chain,
               w->isWindow() ? " (top-level window)" : "", g.x(), g.y(), g.width(), g.height(), text,
               nw_ms() - m_pressMs);
    }

    // ---- experiment: swallow touches in the right-edge strip, show a simulated label ----

    bool swallowBegin(int x, int y, int npoints) {
        if (!m_expActive || m_swal || !m_readerOpen || npoints != 1)
            return false;
        const int W = screenWidth(), H = screenHeight();
        if (W <= 0 || H <= 0 || x < W - NW_STRIP_PX || y < NW_STRIP_TOP_PX || y > H - NW_STRIP_BOTTOM_PX)
            return false;
        char chain[200], text[8];
        nw_chain_of(QApplication::widgetAt(x, y), 8, chain, sizeof(chain), text, sizeof(text));
        if (!strstr(chain, "GestureReceivingContainer") || strstr(chain, "ReadingMenu") ||
            strstr(chain, "QuickAccess") || strstr(chain, "FrontLightPopup"))
            return false;
        int color = 0;
        nw_read_int(NW_BL "/lm3630a_led/color", &color);
        m_swal = true;
        m_swalCount++;
        m_swalX0 = x;
        m_swalY0 = y;
        m_swalStartColor = color < 0 ? 0 : (color > 10 ? 10 : color);
        m_swalMoved = false;
        m_swalLastPct = -1;
        m_swalLastLabelMs = 0;
        m_swalLastEvt = nw_ms();
        if (m_swalCount <= 40)
            nw_log("experiment: swallowing touch #%d at (%d,%d), start color=%d", m_swalCount, x, y,
                   m_swalStartColor);
        return true;
    }

    bool swallowUpdate(int x, int y) {
        const long long now = nw_ms();
        m_swalLastEvt = now;
        const int H = screenHeight();
        const int dy = m_swalY0 - y;   // finger up = positive = warmer
        if (dy > 30 || dy < -30 || x - m_swalX0 > 60 || m_swalX0 - x > 60)
            m_swalMoved = true;
        if (!m_swalMoved)
            return true;
        double v = m_swalStartColor + (double)dy * 10.0 / (double)(H > 0 ? H : 1448);
        if (v < 0)
            v = 0;
        if (v > 10)
            v = 10;
        const int pct = ((int)(v + 0.5)) * 10;
        if (pct != m_swalLastPct && now - m_swalLastLabelMs >= 120) {
            m_swalLastPct = pct;
            m_swalLastLabelMs = now;
            setLabel(pct);
        }
        return true;
    }

    bool swallowEnd(int x, int y) {
        m_swalLastEvt = nw_ms();
        m_swal = false;
        m_restoreAt = nw_ms() + 1500;
        if (m_swalCount <= 40)
            nw_log("experiment: swallowed touch ended at (%d,%d): %s, simulated value %d%%, menu visible now: %d",
                   x, y, m_swalMoved ? "SWIPE" : "TAP (not replayed in this build)", m_swalLastPct,
                   menuVisible() ? 1 : 0);
        return true;
    }

    bool menuVisible() const {
        const QList<QWidget *> all = QApplication::allWidgets();
        for (int i = 0; i < all.size(); i++)
            if (!strcmp(nw_cls(all.at(i)), "ReadingMenuView") && all.at(i)->isVisible())
                return true;
        return false;
    }

    QWidget *findLabel() {
        const int W = screenWidth();
        QWidget *lab = QApplication::widgetAt(W / 2, 45);
        if (!lab || strcmp(nw_cls(lab), "TouchLabel") != 0)
            return 0;
        QWidget *par = lab->parentWidget();
        if (!par || strcmp(nw_cls(par), "ReadingFooter") != 0)
            return 0;
        return lab;
    }

    void setLabel(int pct) {
        QWidget *lab = findLabel();
        if (!lab) {
            nw_log("experiment: reader label not found at top centre");
            return;
        }
        const QString cur = lab->property("text").toString();
        if (cur != m_ourText || m_label.isNull()) {
            m_origText = cur;
            m_label = lab;
        }
        m_ourText = QString::fromLatin1("Warmth: %1%").arg(pct);
        lab->setProperty("text", QVariant(m_ourText));
    }

    void restoreLabel() {
        m_restoreAt = 0;
        if (m_label.isNull())
            return;
        if (m_label->property("text").toString() == m_ourText)
            m_label->setProperty("text", QVariant(m_origText));
        m_label.clear();
        m_ourText.clear();
    }

    // ---- observation of all gestures ---------------------------------------------------

    void press(int src, int x, int y) {
        NwTrack &t = m_tr[src];
        if (t.down && t.sx == x && t.sy == y)
            return;   // the same press, seen again as it propagates to a parent widget
        t.down = true;
        t.sx = t.lx = x;
        t.sy = t.ly = y;
        t.t0 = nw_ms();
        t.updates = 0;
        t.chain[0] = '\0';
        const int w = screenWidth();
        t.edgeL = w > 0 && x < w * NW_EDGE_PCT / 100;
        t.edgeR = w > 0 && x > w * (100 - NW_EDGE_PCT) / 100;
        if (t.edgeL || t.edgeR) {
            char text[8];
            nw_chain_of(QApplication::widgetAt(x, y), 8, t.chain, sizeof(t.chain), text, sizeof(text));
            m_windowUntil = nw_ms() + NW_WINDOW_MS;
            m_pressMs = t.t0;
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
        t.updates++;
        if (t.edgeR && t.updates <= 6 && m_recvLogs < 60) {
            m_recvLogs++;
            nw_log("    move#%d +%lldms dx=%d dy=%d", t.updates, nw_ms() - t.t0, x - t.sx, y - t.sy);
        }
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
    long long m_pressMs;
    long long m_dumpAt;
    bool m_expActive;
    bool m_expLogged;
    bool m_swal;
    int m_swalCount;
    int m_swalX0, m_swalY0;
    int m_swalStartColor;
    bool m_swalMoved;
    int m_swalLastPct;
    long long m_swalLastLabelMs;
    long long m_swalLastEvt;
    long long m_restoreAt;
    int m_recvLogs;
    QPointer<QWidget> m_label;
    QString m_origText;
    QString m_ourText;
    char m_dumpWhy[64];
    char m_lastValues[200];
    char m_lastConf[2048];
    char m_lastSample[260];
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

    nw_log("=== NickelWarmth " NW_VER " %s, Qt %s, boot-guard count %d ===",
           NH_VERSION, qVersion(), starts + 1);
    app->installEventFilter(new NwFilter());   // no parent: lives as long as the app
    nw_log("startup: observer installed; no light setting is ever written by this build");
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
    ok = nw_del(NW_EXPERIMENT) && ok;
    ok = nw_del(NW_DIR "/uninstall") && ok;
    ok = nw_del(NW_DIR "/uninstall-now") && ok;
    if (access(NW_DIR, F_OK) == 0)
        ok = nh_delete_dir(NW_DIR) && ok;
    return ok;
}

static struct nh_info NickelWarmthInfo = {
    .name            = "NickelWarmth",
    .desc            = "Diagnostic build for a right-edge warm-light swipe (v0.3).",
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
