// NickelWarmth v0.5 -- right-edge vertical swipe adjusts the front-light warmth
// (colour temperature) while reading, for the Kobo Clara BW (firmware 4.46.x).
//
// How it works (all verified by reading libnickel 4.44 offline; NOT yet run on a device):
//   * Touch input is only WATCHED through an app-wide Qt event filter (nothing is consumed).
//   * A touch that starts in a narrow strip at the right edge of the book page and then moves
//     mostly vertically becomes a "warmth gesture".
//   * Warmth is changed through Nickel's own FrontLight::setTemperature(), i.e. the same code
//     path Nickel's bedtime mode uses. No sysfs / config file is touched by this mod.
//   * Nickel normally opens its reading menu on such a swipe (ReadingView::processSwipe). That
//     function first asks BrightnessEventFilter::isBrightnessGestureStarted(); we hook that one
//     query and answer "yes" while a warmth gesture is running, so the menu is not opened.
//   * The "Warmth: NN%" text uses Nickel's own header signal (the one that shows
//     "Brightness: NN%" for the left-edge swipe), and its own timeout() signal to restore the
//     chapter text afterwards.
//
// Second feature (v0.5): holding two fingers still on the book page for 0.7 s toggles dark mode.
// This uses the same technique as NickelMenu's "dark_mode" action (a temporary Settings object
// retyped as ReadingSettings, then a show event to the ReadingView to repaint it).
//
// Safety design:
//   * This mod NEVER writes to the user partition (/mnt/onboard) while running: no log file,
//     no config, no guard file. Diagnostics go to syslog only (nh_log).
//   * NickelHook failsafe (the library is disarmed only after it survived 30 s of startup).
//   * Every libnickel symbol is looked up as optional. If one is missing (other firmware), the
//     mod stays inactive and does nothing -- it never fails the NickelHook init.
//   * Uninstall: create an empty file named  nickelwarmth_uninstall  in the root of the
//     KOBOeReader drive and reboot.
//
// Not done in this version: Nickel's stored "ColorSetting" is not updated (it is only written
// by Nickel's light popup when it closes), so the value you set by swiping is not remembered
// across a reboot.

#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QDesktopWidget>
#include <QEvent>
#include <QList>
#include <QMetaObject>
#include <QMouseEvent>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QShowEvent>
#include <QString>
#include <QThread>
#include <QTimerEvent>
#include <QTouchEvent>
#include <QWidget>

#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <NickelHook.h>

#ifndef NH_VERSION
#define NH_VERSION "dev"
#endif

#define NW_VER "v0.5"

// ---- tunables -----------------------------------------------------------------------

#define NW_STRIP_PX       110   // width of the active strip at the right screen edge
#define NW_TOP_PX         110   // ignore touches starting this close to the top (recent-books swipe)
#define NW_BOTTOM_PX       60   // ignore touches starting this close to the bottom (scrubber)
#define NW_SLOP_PX         12   // vertical travel before the gesture is recognised
#define NW_DOMINANCE_X10   15   // |dy| must be >= 1.5 * |dx|
#define NW_SUPPRESS_TAIL_MS 700 // keep the menu suppressed this long after the finger lifts
#define NW_RESTORE_MS     1000  // restore the chapter text this long after the finger lifts
#define NW_TICK_MS          50
#define NW_TWO_HOLD_MS    700   // two fingers held still this long toggle dark mode
#define NW_TWO_SLOP_PX     30   // how far either finger may wander during the hold
#define NW_WATCHDOG_MS    3000  // an engaged gesture with no input for this long is abandoned

// ---- pure logic (no Qt, unit-tested on the host) -----------------------------------------

struct NwGesture {
    enum State { Idle, Tracking, Engaged, Rejected };

    State st;
    int   x0, y0;      // where the touch started
    int   yEng;        // y at the moment the gesture engaged
    int   w, h;        // screen size
    double pct0;       // warmth (0..100) when the gesture engaged

    NwGesture() { reset(); }

    void reset() { st = Idle; x0 = y0 = yEng = 0; w = h = 0; pct0 = 0.0; }

    // Is a touch starting at (x, y) inside the active strip?
    static bool inStrip(int x, int y, int sw, int sh) {
        return x >= sw - NW_STRIP_PX && x < sw && y >= NW_TOP_PX && y <= sh - NW_BOTTOM_PX;
    }

    bool begin(int x, int y, int sw, int sh) {
        reset();
        if (sw <= 0 || sh <= 0 || !inStrip(x, y, sw, sh))
            return false;
        st = Tracking; x0 = x; y0 = y; w = sw; h = sh;
        return true;
    }

    // Feed a move. Returns true exactly once: when the gesture becomes a warmth gesture.
    bool move(int x, int y) {
        if (st != Tracking)
            return false;
        const int dx = x - x0, dy = y - y0;
        const int adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
        if (adx >= NW_SLOP_PX && adx * 10 > ady * 10) {   // clearly horizontal: not ours
            st = Rejected;
            return false;
        }
        if (ady >= NW_SLOP_PX && ady * 10 >= adx * NW_DOMINANCE_X10) {
            st = Engaged;
            yEng = y;
            return true;
        }
        return false;
    }

    // Warmth percentage for the finger at y (swipe up = warmer). A stroke over 80 % of the
    // screen height sweeps the whole range, so that it can be done inside the active area.
    double pctAt(int y) const {
        double p = pct0 + (double)(yEng - y) * 100.0 / ((double)h * 0.8);
        if (p < 0.0) p = 0.0;
        if (p > 100.0) p = 100.0;
        return p;
    }
};

// percentage (0..100) -> step index (0..n)
static int nw_pct_to_idx(double pct, int n) {
    if (n < 1) n = 1;
    int idx = (int)(pct * (double)n / 100.0 + 0.5);
    if (idx < 0) idx = 0;
    if (idx > n) idx = n;
    return idx;
}

// step index (0..n) -> Nickel temperature value in [tmin, tmax]
static int nw_idx_to_temp(int idx, int n, int tmin, int tmax) {
    if (n < 1) n = 1;
    if (idx <= 0) return tmin;
    if (idx >= n) return tmax;
    return tmin + (int)(((long long)(tmax - tmin) * idx) / n);
}

// Nickel temperature value -> percentage (0..100)
static double nw_temp_to_pct(int t, int tmin, int tmax) {
    if (tmax <= tmin) return 0.0;
    double p = (double)(t - tmin) * 100.0 / (double)(tmax - tmin);
    if (p < 0.0) p = 0.0;
    if (p > 100.0) p = 100.0;
    return p;
}

#ifndef NW_HOST_TEST

// ---- libnickel entry points (resolved by NickelHook, all optional) ------------------------

namespace {

typedef int  (*fn_get_t)(void *self);                          // int FrontLight::xxx() const
typedef void (*fn_set_t)(void *self, int temp, bool b, int ms); // FrontLight::setTemperature
typedef void (*fn_hdr_t)(void *self, const QString &a, const QString &b);
typedef void (*fn_sig_t)(void *self);
typedef bool (*fn_bool_t)(void *self);

fn_get_t  p_temperature   = NULL;
fn_get_t  p_minTemp       = NULL;
fn_get_t  p_maxTemp       = NULL;
fn_get_t  p_numIntervals  = NULL;
fn_get_t  p_brightness    = NULL;
fn_set_t  p_setTemperature = NULL;
fn_hdr_t  p_updateHeader  = NULL;
fn_sig_t  p_timeoutSignal = NULL;
fn_bool_t o_isBrightnessGestureStarted = NULL;

// The FrontLight methods above only forward to ChannelMixer::sharedInstance() and never touch
// "this"; a harmless zeroed buffer is passed anyway.
static char g_dummyFrontLight[64] __attribute__((aligned(8)));

volatile bool g_suppress = false;   // true while a warmth gesture owns the touch

long long nw_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

const char *nw_cls(const QObject *o) {
    return o ? o->metaObject()->className() : "";
}

// Is the touch on the book page of the reader (and not on a menu/dialog)?
bool nw_on_book_page(const QPoint &g) {
    QWidget *w = QApplication::widgetAt(g);
    bool reading = false, page = false;
    for (int depth = 0; w && depth < 24; ++depth, w = w->parentWidget()) {
        const char *c = nw_cls(w);
        if (!strcmp(c, "ReadingView")) reading = true;
        else if (!strcmp(c, "CustomWebView") || !strcmp(c, "KepubBookReader")) page = true;
        else if (!strcmp(c, "ReadingMenuView") || !strncmp(c, "QuickAccess", 11) ||
                 !strcmp(c, "ConfirmationDialog") || !strcmp(c, "FrontLightPopup"))
            return false;
    }
    return reading && page;
}

// Find Nickel's BrightnessEventFilter (the object behind the left-edge brightness swipe).
QObject *nw_scan(QObject *o, int depth, int *budget) {
    if (!o || depth > 7 || *budget <= 0) return NULL;
    --*budget;
    if (!strcmp(nw_cls(o), "BrightnessEventFilter")) return o;
    const QObjectList &kids = o->children();
    for (int i = 0; i < kids.size(); ++i)
        if (QObject *r = nw_scan(kids.at(i), depth + 1, budget)) return r;
    return NULL;
}

QObject *nw_find_filter() {
    int budget = 40000;
    if (QObject *r = nw_scan(QCoreApplication::instance(), 0, &budget)) return r;
    const QWidgetList tops = QApplication::topLevelWidgets();
    for (int i = 0; i < tops.size(); ++i)
        if (QObject *r = nw_scan(tops.at(i), 0, &budget)) return r;
    return NULL;
}


// ---- dark mode toggle (same technique as NickelMenu's nickel_setting dark_mode) ---------------

static bool nw_toggle_dark_real() {
    static bool logged = false;
    typedef void *(*ctor_t)(void *, void *, bool);
    typedef void *(*ctor_old_t)(void *, void *);
    typedef void *(*dtor_t)(void *);
    typedef void *(*dev_t_)();
    typedef bool (*get_t)(void *);
    typedef bool (*set_t)(void *, bool);
    typedef void *(*mwc_t)();
    typedef QWidget *(*view_t)(void *);

    ctor_t     c1 = (ctor_t)dlsym(RTLD_DEFAULT, "_ZN8SettingsC2ERK6Deviceb");
    ctor_old_t c0 = (ctor_old_t)dlsym(RTLD_DEFAULT, "_ZN8SettingsC2ERK6Device");
    dtor_t     dt = (dtor_t)dlsym(RTLD_DEFAULT, "_ZN8SettingsD2Ev");
    dev_t_     gd = (dev_t_)dlsym(RTLD_DEFAULT, "_ZN6Device16getCurrentDeviceEv");
    get_t      gm = (get_t)dlsym(RTLD_DEFAULT, "_ZN15ReadingSettings11getDarkModeEv");
    set_t      sm = (set_t)dlsym(RTLD_DEFAULT, "_ZN15ReadingSettings11setDarkModeEb");
    void *vtS  = dlsym(RTLD_DEFAULT, "_ZTV8Settings");
    void *vtR  = dlsym(RTLD_DEFAULT, "_ZTV15ReadingSettings");
    mwc_t      mw = (mwc_t)dlsym(RTLD_DEFAULT, "_ZN20MainWindowController14sharedInstanceEv");
    view_t     cv = (view_t)dlsym(RTLD_DEFAULT, "_ZNK20MainWindowController11currentViewEv");
    if (!(c1 || c0) || !dt || !gd || !gm || !sm || !vtS || !vtR) {
        if (!logged) { logged = true; nh_log("dark mode: required libnickel symbols missing; feature off"); }
        return false;
    }
    void *dev = gd();
    if (!dev) return false;

    static char buf[256] __attribute__((aligned(8)));
    void **vp = reinterpret_cast<void **>(buf);
    memset(buf, 0, sizeof buf);
    if (c1) c1(buf, dev, false); else c0(buf, dev);
    void *want = (char *)vtS + 8, *rs = (char *)vtR + 8;
    if (*vp != want) {                       // layout not as expected: do nothing
        dt(buf);
        if (!logged) { logged = true; nh_log("dark mode: unexpected Settings layout; feature off"); }
        return false;
    }
    *vp = rs;
    const bool cur = gm(buf);
    *vp = rs;
    sm(buf, !cur);
    *vp = rs;
    const bool now = gm(buf);
    *vp = rs;
    dt(buf);
    nh_log("dark mode: %s -> %s", cur ? "on" : "off", now ? "on" : "off");

    // repaint the reader, as NickelMenu does
    if (mw && cv) {
        if (void *m = mw()) {
            QWidget *w = cv(m);
            if (w && w->objectName() == QLatin1String("ReadingView")) {
                QShowEvent ev;
                QApplication::sendEvent(w, &ev);
            }
        }
    }
    return now != cur;
}

bool (*p_toggleDark)() = nw_toggle_dark_real;   // replaced by the host simulation

class NwFilter : public QObject {
public:
    NwFilter()
        : QObject(0), m_sawTouch(false), m_trackId(-1), m_tmin(0), m_tmax(0), m_n(10),
          m_lastIdx(-1), m_lastShown(-1), m_headerSent(false), m_timer(0), m_suppressUntil(0),
          m_restoreAt(0), m_lastInput(0), m_engages(0), m_notFoundLogged(false),
          m_two(0), m_twoStart(0) { m_id[0] = m_id[1] = -1; }

    virtual bool eventFilter(QObject *, QEvent *ev) {
        switch (ev->type()) {
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
        case QEvent::TouchCancel:
            m_sawTouch = true;
            touch(static_cast<QTouchEvent *>(ev), ev->type());
            break;
        case QEvent::MouseButtonPress:
            if (!m_sawTouch) {
                const QMouseEvent *me = static_cast<QMouseEvent *>(ev);
                press(0, me->globalPos());
            }
            break;
        case QEvent::MouseMove:
            if (!m_sawTouch) move(static_cast<QMouseEvent *>(ev)->globalPos());
            break;
        case QEvent::MouseButtonRelease:
            if (!m_sawTouch) release();
            break;
        default:
            break;
        }
        return false;   // never consume anything
    }

protected:
    virtual void timerEvent(QTimerEvent *e) {
        if (e->timerId() != m_timer) return;
        const long long now = nw_ms();
        checkTwoHold(now);
        if (m_two == 1 && now - m_twoStart > NW_WATCHDOG_MS) m_two = 2;
        if (m_g.st == NwGesture::Engaged && now - m_lastInput > NW_WATCHDOG_MS) {
            nh_log("watchdog: gesture abandoned (no touch-end received)");
            release();
        }
        if (g_suppress && m_g.st != NwGesture::Engaged && now >= m_suppressUntil)
            g_suppress = false;
        if (m_restoreAt && m_g.st != NwGesture::Engaged && now >= m_restoreAt) {
            restoreHeader();
            m_restoreAt = 0;
        }
        if (!g_suppress && !m_restoreAt && m_two != 1) {
            killTimer(m_timer);
            m_timer = 0;
        }
    }

private:
    void touch(QTouchEvent *te, QEvent::Type type) {
        const QList<QTouchEvent::TouchPoint> &pts = te->touchPoints();
        if (pts.isEmpty()) return;
        if (type != QEvent::TouchBegin && type != QEvent::TouchUpdate) m_two = 0;   // all fingers up
        if (type == QEvent::TouchBegin && pts.size() == 1) m_two = 0;
        if (pts.size() > 1) {            // multi-touch: never the warmth gesture
            if (m_g.st == NwGesture::Engaged) release();
            else m_g.reset();
            if (type != QEvent::TouchUpdate && type != QEvent::TouchBegin) return;
            twoFingers(pts);
            return;
        }
        if (m_two == 1) m_two = 2;       // one finger lifted: cancelled
        const QTouchEvent::TouchPoint &p = pts.first();
        const QPoint g = p.screenPos().toPoint();
        if (type == QEvent::TouchBegin) {
            press(p.id(), g);
        } else if (type == QEvent::TouchUpdate) {
            if (m_g.st == NwGesture::Idle || p.id() != m_trackId) return;
            move(g);
        } else {                          // TouchEnd / TouchCancel
            if (p.id() == m_trackId) release();
        }
    }

    void twoFingers(const QList<QTouchEvent::TouchPoint> &pts) {
        if (pts.size() != 2) { if (m_two == 1) m_two = 2; return; }
        const QPoint a = pts.at(0).screenPos().toPoint(), b = pts.at(1).screenPos().toPoint();
        if (m_two == 0) {
            if (!nw_on_book_page(a) || !nw_on_book_page(b)) { m_two = 2; return; }
            m_two = 1;
            m_twoStart = nw_ms();
            m_id[0] = pts.at(0).id(); m_id[1] = pts.at(1).id();
            m_p0[0] = a; m_p0[1] = b;
            ensureTimer();
            return;
        }
        if (m_two == 1) {
            if (pts.at(0).id() != m_id[0] || pts.at(1).id() != m_id[1] ||
                (a - m_p0[0]).manhattanLength() > NW_TWO_SLOP_PX ||
                (b - m_p0[1]).manhattanLength() > NW_TWO_SLOP_PX)
                m_two = 2;               // moved: a pinch or a swipe, not a hold
        }
    }

    void checkTwoHold(long long now) {
        if (m_two == 1 && now - m_twoStart >= NW_TWO_HOLD_MS) {
            m_two = 2;                   // fire once per touch sequence
            p_toggleDark();
        }
    }

    void press(int id, const QPoint &g) {
        if (m_g.st == NwGesture::Engaged) return;      // duplicate delivery of the same event
        const QRect sc = QApplication::desktop()->screenGeometry();
        m_g.reset();
        m_trackId = id;
        if (!NwGesture::inStrip(g.x(), g.y(), sc.width(), sc.height())) return;
        if (!nw_on_book_page(g)) return;
        m_g.begin(g.x(), g.y(), sc.width(), sc.height());
    }

    void move(const QPoint &g) {
        m_lastInput = nw_ms();
        if (m_g.st == NwGesture::Tracking) {
            if (m_g.move(g.x(), g.y()))
                engage(g);
        } else if (m_g.st == NwGesture::Engaged) {
            update(g.y());
        }
    }

    void release() {
        if (m_g.st == NwGesture::Engaged) {
            const long long now = nw_ms();
            m_suppressUntil = now + NW_SUPPRESS_TAIL_MS;
            m_restoreAt = now + NW_RESTORE_MS;
            m_g.st = NwGesture::Idle;
            ensureTimer();
        } else {
            m_g.reset();
        }
        m_trackId = -1;
    }

    void ensureTimer() {
        if (!m_timer) m_timer = startTimer(NW_TICK_MS);
    }

    void engage(const QPoint &g) {
        if (!p_setTemperature || !p_minTemp || !p_maxTemp || !p_temperature) { m_g.reset(); return; }
        if (p_brightness && p_brightness(g_dummyFrontLight) <= 0) {   // light is off
            m_g.st = NwGesture::Rejected;
            return;
        }
        m_tmin = p_minTemp(g_dummyFrontLight);
        m_tmax = p_maxTemp(g_dummyFrontLight);
        m_n = p_numIntervals ? p_numIntervals(g_dummyFrontLight) : 10;
        if (m_n < 2 || m_n > 64) m_n = 10;
        if (m_tmax <= m_tmin) { m_g.st = NwGesture::Rejected; return; }

        // Nickel's value is a Kelvin-like number: HIGHER = COOLER. Warmth percentage is its inverse.
        m_g.pct0 = 100.0 - nw_temp_to_pct(p_temperature(g_dummyFrontLight), m_tmin, m_tmax);
        m_lastIdx = nw_pct_to_idx(m_g.pct0, m_n);
        m_lastShown = -1;
        m_headerSent = false;

        g_suppress = true;          // from now on Nickel must not open its menu for this touch
        m_lastInput = nw_ms();
        m_restoreAt = 0;
        ensureTimer();

        if (m_engages < 3) {
            ++m_engages;
            nh_log("warmth gesture: range %d..%d, %d steps, start %.0f%%", m_tmin, m_tmax, m_n, m_g.pct0);
        }
        m_filter = nw_find_filter();
        if (!m_filter && !m_notFoundLogged) {
            m_notFoundLogged = true;
            nh_log("indicator: BrightnessEventFilter not found; warmth still works without text");
        }
        update(g.y());
    }

    void update(int y) {
        const int idx = nw_pct_to_idx(m_g.pctAt(y), m_n);
        if (idx != m_lastIdx) {
            m_lastIdx = idx;
            p_setTemperature(g_dummyFrontLight, nw_idx_to_temp(m_n - idx, m_n, m_tmin, m_tmax), true, 0);
        }
        showHeader(idx * 100 / m_n);
    }

    void showHeader(int pct) {
        if (pct == m_lastShown) return;
        m_lastShown = pct;
        if (!m_filter || !p_updateHeader) return;
        p_updateHeader(m_filter.data(), QString::fromLatin1("Warmth: ") + QString::number(pct) + QString::fromLatin1("%"), QString());
        m_headerSent = true;
    }

    void restoreHeader() {
        if (m_headerSent && m_filter && p_timeoutSignal)
            p_timeoutSignal(m_filter.data());
        m_headerSent = false;
        m_lastShown = -1;
    }

    bool       m_sawTouch;
    int        m_trackId;
    NwGesture  m_g;
    int        m_tmin, m_tmax, m_n, m_lastIdx, m_lastShown;
    bool       m_headerSent;
    int        m_timer;
    long long  m_suppressUntil, m_restoreAt, m_lastInput;
    int        m_engages;
    bool       m_notFoundLogged;
    // two-finger hold: 0 = idle, 1 = tracking, 2 = fired or cancelled (wait for all fingers up)
    int        m_two;
    long long  m_twoStart;
    int        m_id[2];
    QPoint     m_p0[2];
    QPointer<QObject> m_filter;
};

} // namespace

// ---- hook: Nickel asks this before opening the reading menu on a swipe --------------------

extern "C" __attribute__((visibility("default"))) bool nw_isBrightnessGestureStarted(void *self) {
    const bool r = o_isBrightnessGestureStarted ? o_isBrightnessGestureStarted(self) : false;
    return r || g_suppress;
}

// ---- NickelHook wiring --------------------------------------------------------------

static int nw_init() {
    if (!p_setTemperature || !p_temperature || !p_minTemp || !p_maxTemp) {
        nh_log("inactive: FrontLight temperature API not found in this firmware");
        return 0;
    }
    QCoreApplication *app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread() || !qobject_cast<QApplication *>(app)) {
        nh_log("inactive: no QApplication on the main thread yet");
        return 0;
    }
    app->installEventFilter(new NwFilter());   // no parent: lives as long as the app
    nh_log("NickelWarmth " NW_VER " active (hook %s, indicator %s)",
           o_isBrightnessGestureStarted ? "on" : "MISSING",
           (p_updateHeader && p_timeoutSignal) ? "on" : "off");
    return 0;
}

static struct nh_info NickelWarmthInfo = {
    .name            = "NickelWarmth",
    .desc            = "Right-edge vertical swipe adjusts the front-light warmth while reading.",
    .uninstall_flag  = "/mnt/onboard/nickelwarmth_uninstall",   // create this empty file, reboot
    .uninstall_xflag = NULL,
    .failsafe_delay  = 30,
};

static struct nh_hook NickelWarmthHook[] = {
    {
        .sym      = "_ZN21BrightnessEventFilter26isBrightnessGestureStartedEv",
        .sym_new  = "nw_isBrightnessGestureStarted",
        .lib      = "libnickel.so.1.0.0",
        .out      = nh_symoutptr(o_isBrightnessGestureStarted),
        .desc     = "do not open the reading menu during a warmth swipe",
        .optional = true,
    },
    {0},
};

static struct nh_dlsym NickelWarmthDlsym[] = {
    {.name = "_ZNK10FrontLight11temperatureEv",          .out = nh_symoutptr(p_temperature),    .desc = "current warmth",  .optional = true},
    {.name = "_ZNK10FrontLight14minTemperatureEv",       .out = nh_symoutptr(p_minTemp),        .desc = "min warmth",      .optional = true},
    {.name = "_ZNK10FrontLight14maxTemperatureEv",       .out = nh_symoutptr(p_maxTemp),        .desc = "max warmth",      .optional = true},
    {.name = "_ZNK10FrontLight23numTemperatureIntervalsEv", .out = nh_symoutptr(p_numIntervals), .desc = "warmth steps",    .optional = true},
    {.name = "_ZNK10FrontLight10brightnessEv",           .out = nh_symoutptr(p_brightness),     .desc = "brightness",      .optional = true},
    {.name = "_ZN10FrontLight14setTemperatureEibi",      .out = nh_symoutptr(p_setTemperature), .desc = "set warmth",      .optional = true},
    {.name = "_ZN21BrightnessEventFilter22updateBrightnessHeaderERK7QStringS2_",
                                                         .out = nh_symoutptr(p_updateHeader),   .desc = "header text",     .optional = true},
    {.name = "_ZN21BrightnessEventFilter7timeoutEv",     .out = nh_symoutptr(p_timeoutSignal),  .desc = "restore header",  .optional = true},
    {0},
};

NickelHook(
    .init      = &nw_init,
    .info      = &NickelWarmthInfo,
    .hook      = NickelWarmthHook,
    .dlsym     = NickelWarmthDlsym,
)

#else  // NW_HOST_TEST -------------------------------------------------------------------

#include <assert.h>
#include <stdio.h>

int main() {
    const int W = 1072, H = 1448;

    // strip geometry
    assert(NwGesture::inStrip(1050, 700, W, H));
    assert(!NwGesture::inStrip(500, 700, W, H));          // middle of the page
    assert(!NwGesture::inStrip(10, 700, W, H));           // left edge = Nickel brightness
    assert(!NwGesture::inStrip(1050, 20, W, H));          // top edge = recent books
    assert(!NwGesture::inStrip(1050, H - 10, W, H));      // bottom = scrubber
    assert(NwGesture::inStrip(W - NW_STRIP_PX, 700, W, H));
    assert(!NwGesture::inStrip(W - NW_STRIP_PX - 1, 700, W, H));

    // vertical swipe engages, up = warmer
    NwGesture g;
    assert(g.begin(1050, 900, W, H));
    assert(!g.move(1050, 895));                            // below slop
    assert(g.move(1049, 880));                             // 20 px up -> engaged
    g.pct0 = 50.0;
    assert(g.pctAt(880) == 50.0);
    assert(g.pctAt(880 - H / 10) > 62.0 && g.pctAt(880 - H / 10) < 63.0);   // up 10 % of height
    assert(g.pctAt(880 + H / 10) > 37.0 && g.pctAt(880 + H / 10) < 38.0);   // down = cooler
    assert(g.pctAt(-5000) == 100.0 && g.pctAt(5000) == 0.0);                // clamped
    assert(!g.move(1049, 870));                            // already engaged: only once

    // horizontal swipe is rejected and never engages later
    NwGesture h;
    assert(h.begin(1050, 900, W, H));
    assert(!h.move(1000, 905));
    assert(h.st == NwGesture::Rejected);
    assert(!h.move(1000, 600));
    assert(h.st == NwGesture::Rejected);

    // diagonal: needs 1.5x vertical dominance
    NwGesture d;
    assert(d.begin(1050, 900, W, H));
    assert(!d.move(1065, 880));                            // dy=20, dx=15 -> not yet
    assert(d.move(1065, 870));                             // dy=30, dx=15 -> engaged

    // outside the strip never starts
    NwGesture o;
    assert(!o.begin(500, 900, W, H));
    assert(!o.move(500, 700));

    // percentage <-> step <-> temperature
    assert(nw_pct_to_idx(0.0, 10) == 0 && nw_pct_to_idx(100.0, 10) == 10);
    assert(nw_pct_to_idx(4.9, 10) == 0 && nw_pct_to_idx(5.0, 10) == 1);
    assert(nw_pct_to_idx(-3.0, 10) == 0 && nw_pct_to_idx(250.0, 10) == 10);
    assert(nw_idx_to_temp(0, 10, 1500, 6500) == 1500);
    assert(nw_idx_to_temp(10, 10, 1500, 6500) == 6500);
    assert(nw_idx_to_temp(5, 10, 1500, 6500) == 4000);
    assert(nw_temp_to_pct(1500, 1500, 6500) == 0.0);
    assert(nw_temp_to_pct(6500, 1500, 6500) == 100.0);
    assert(nw_temp_to_pct(4000, 1500, 6500) == 50.0);
    assert(nw_temp_to_pct(9999, 1500, 6500) == 100.0);
    assert(nw_temp_to_pct(5, 6500, 1500) == 0.0);          // inverted/bad range: no crash
    // round trip
    for (int i = 0; i <= 10; ++i)
        assert(nw_pct_to_idx(nw_temp_to_pct(nw_idx_to_temp(i, 10, 1500, 6500), 1500, 6500), 10) == i);

    // a stroke from near the bottom to near the top sweeps the whole range
    NwGesture f;
    assert(f.begin(1050, H - 70, W, H));
    assert(f.move(1050, H - 70 - 20));
    f.pct0 = 0.0;
    assert(f.pctAt(H - 70 - 20 - (int)(H * 0.8)) >= 99.9);
    assert(f.pctAt(100) == 100.0);

    printf("all host tests passed\n");
    return 0;
}

#endif
