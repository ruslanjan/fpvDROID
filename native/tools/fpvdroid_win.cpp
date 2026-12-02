// fpvdroid_win: fpvDROID on Windows. One window with the picture. A menu bar (and the same menu on a right click)
// does what the app's menu does, and so do the keys:
//   1-8 channel   Left/Right channel   Up/Down or B band   S scan   F / F11 / double click: full screen
//   C comb filter   L smooth lines   D diversity   T tune beside the channel   M 40 / 20 MS/s   W 4:3 / 16:9
//   H hide the status line   Esc leave full screen
//   P spectrum: the band swept over and over, its channels marked under the graph (click one to watch it)
// The adapter needs the WinUSB driver (Zadig; docs/development.md). Settings are kept in %APPDATA%\fpvdroid.ini,
// the log goes to %APPDATA%\fpvdroid.log.
//   fpvdroid --shot FILE.bmp [SECONDS]   write what the window shows after SECONDS (5) and quit: the self-check
// fpvdroid_sim is the same with a recording played back as the adapter (KP_SIM_FILE, tools/sim_receiver.cpp).
//   fpvdroid --spectrum                  start in the spectrum view (with --shot: its self-check)
// Not here yet: goggles, gain by hand, the low-latency renderer (render/ is OpenGL ES).
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "radio.h"
#ifndef KP_SIM
#include <libusb.h>

#include "receiver.h"
#include "usbmode.h"
#endif

namespace {

// android/.../Settings.kt: Channels
const char kBands[] = "RFABEL";
const char *const kBandNames[] = {"Raceband", "Fatshark", "Boscam A", "Boscam B", "Boscam E", "Lowband"};
const int kMhz[6][8] = {{5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917}, {5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880},
                        {5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725}, {5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866},
                        {5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945}, {5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621}};

// What the keys set, as the app's Settings has it (same defaults). Kept in the ini file as it is set.
struct Settings {
  int mhz = 0;  // 0: none picked yet, the first start scans
  int band = 0, comb = 1, smooth = 1, diversity = 1, offset = 1, rate40 = 1, wide = 0;
};
const struct { const char *name; int Settings::*field; } kKeys[] = {
    {"mhz", &Settings::mhz}, {"band", &Settings::band}, {"comb", &Settings::comb}, {"smooth", &Settings::smooth},
    {"diversity", &Settings::diversity}, {"offset", &Settings::offset}, {"rate40", &Settings::rate40},
    {"wide", &Settings::wide}};

std::string g_ini;
std::unique_ptr<kp::Radio> g_radio;
HWND g_hwnd;
bool g_osd = true;             // the status line over the picture (the window's thread)
const char *g_shot = nullptr;  // --shot

std::mutex g_m;  // everything below
std::condition_variable g_cv;
Settings g_want;
bool g_scan = false, g_quit = false;
std::string g_status = "Starting...";
std::vector<uint32_t> g_px;  // the picture, as a DIB wants it (BGRX)
int g_fw = 0, g_fh = 0;
bool g_show = false;  // a picture is locked: g_px is on screen
// The spectrum view (P): the radio sweeps the band instead of watching, and the window draws what it has seen.
// Radio::spectrum_json, as far as it is drawn.
struct Spectrum {
  double first = 0, bin = 0, at = 0, at_width = 0;  // MHz; at: the step being taken now
  std::vector<float> db;                            // over the noise floor; NAN: not seen yet
  struct Carrier { double mhz, snr; std::string kind; };
  struct Signal { double lo, hi; std::string label; bool wifi; };
  std::vector<Carrier> carriers;
  std::vector<Signal> signals;
};
bool g_spectrum = false;
Spectrum g_spec;

void save(const Settings &s) {
  if (g_shot) return;  // the self-check leaves the user's settings alone
  for (const auto &k : kKeys)
    WritePrivateProfileStringA("fpvdroid", k.name, std::to_string(s.*k.field).c_str(), g_ini.c_str());
}

void set_status(const std::string &s) {
  {
    std::lock_guard<std::mutex> l(g_m);
    g_status = s;
  }
  PostMessageA(g_hwnd, WM_APP, 0, 0);
}

// Decode thread. RGBX (bytes R, G, B, X) to the DIB's BGRX.
void on_frame(const kp::Frame &f) {
  if (!f.finished()) return;
  const size_t n = static_cast<size_t>(f.width) * f.height;
  const auto *s = reinterpret_cast<const uint32_t *>(f.data);
  {
    std::lock_guard<std::mutex> l(g_m);
    g_px.resize(n);
    for (size_t i = 0; i < n; i++) g_px[i] = (s[i] & 0xff00ff00u) | (s[i] >> 16 & 0xff) | (s[i] & 0xff) << 16;
    g_fw = f.width;
    g_fh = f.height;
  }
  InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ---- status_json, read for the few things shown ----
double jnum(const std::string &j, const char *key, double def = 0) {
  const size_t at = j.find(std::string("\"") + key + "\":");
  return at == std::string::npos ? def : std::atof(j.c_str() + at + std::strlen(key) + 3);
}
bool jbool(const std::string &j, const char *key) {
  const size_t at = j.find(std::string("\"") + key + "\":");
  return at != std::string::npos && j.compare(at + std::strlen(key) + 3, 4, "true") == 0;
}
std::string jstr(const std::string &j, const char *key) {
  const size_t at = j.find(std::string("\"") + key + "\":\"");
  if (at == std::string::npos) return "";
  const size_t from = at + std::strlen(key) + 4;
  return j.substr(from, j.find('"', from) - from);
}

// The span the spectrum view shows for a band (android: Plans.kt, LOW_SPAN and MAIN_SPAN), MHz.
void span_of(int band, int *lo, int *hi) { *lo = band == 5 ? 5340 : 5635, *hi = band == 5 ? 5640 : 5955; }

Spectrum parse_spectrum(const std::string &j) {
  Spectrum s;
  s.first = jnum(j, "first_mhz");
  s.bin = jnum(j, "bin_mhz");
  s.at = jnum(j, "at_mhz");
  s.at_width = jnum(j, "at_width_mhz");
  size_t at = j.find("\"db\":[");
  if (at == std::string::npos) return s;
  for (const char *p = j.c_str() + at + 6; *p && *p != ']';) {
    if (*p == ',') p++;
    else if (*p == 'n') s.db.push_back(NAN), p += 4;
    else {
      char *end;
      s.db.push_back(std::strtof(p, &end));
      if (end == p) break;
      p = end;
    }
  }
  const auto each = [&j](size_t from, const char *open, const auto &f) {  // the objects of one array
    const size_t stop = j.find(']', from);
    for (size_t o = j.find(open, from); o < stop; o = j.find(open, o + 1)) f(j.substr(o, j.find('}', o) - o));
  };
  if ((at = j.find("\"carriers\":[")) != std::string::npos)
    each(at, "{\"mhz\":", [&s](const std::string &o) { s.carriers.push_back({jnum(o, "mhz"), jnum(o, "snr"), jstr(o, "kind")}); });
  if ((at = j.find("\"signals\":[")) != std::string::npos)
    each(at, "{\"lo_mhz\":", [&s](const std::string &o) {
      s.signals.push_back({jnum(o, "lo_mhz"), jnum(o, "hi_mhz"), jstr(o, "label"), jstr(o, "kind") == "wifi"});
    });
  return s;
}

std::string channel_name(int mhz, int band) {
  char b[48];
  for (int i = 0; i < 8; i++)
    if (kMhz[band][i] == mhz) {
      std::snprintf(b, sizeof b, "%c%d  %d MHz", kBands[band], i + 1, mhz);
      return b;
    }
  std::snprintf(b, sizeof b, "%d MHz", mhz);
  return b;
}

#ifndef KP_SIM
// The 8812BU enumerates at USB 2 after a plug; 40 MS/s needs USB 3 (as web/fpvdroid_web.cpp does it).
// Returns wifi-sdr's result name: "Requested" when the adapter is now coming back as a USB 3 device.
std::string usb3() {
  libusb_context *ctx = nullptr;
  if (libusb_init(&ctx) != 0) return "Failed";
  libusb_device **list = nullptr;
  const ssize_t n = libusb_get_device_list(ctx, &list);
  int bus = -1, speed = 0;
  std::string port;
  for (ssize_t i = 0; i < n && bus < 0; i++) {
    libusb_device_descriptor dd{};
    if (libusb_get_device_descriptor(list[i], &dd) != 0 ||
        wsdr::model_pid(dd.idVendor, dd.idProduct) != wsdr::kPid8812bu)
      continue;
    bus = libusb_get_bus_number(list[i]);
    speed = libusb_get_device_speed(list[i]);
    uint8_t ports[8];
    const int np = libusb_get_port_numbers(list[i], ports, 8);
    for (int p = 0; p < np; p++) port += (p ? "." : "") + std::to_string(ports[p]);
  }
  if (list) libusb_free_device_list(list, 1);
  libusb_exit(ctx);
  if (bus < 0) return "NotFound";
  if (speed >= LIBUSB_SPEED_SUPER) return "NotNeeded";
  std::string detail;
  const auto r = wsdr::request_usb3(wsdr::kPid8812bu, bus, port, &detail);
  KP_LOGI("usb3 switch: %s %s", wsdr::usb3_switch_name(r), detail.c_str());
  return wsdr::usb3_switch_name(r);
}
#endif

bool connect() {
#ifndef KP_SIM
  const std::string sw = usb3();
  if (sw == "NotFound") {
    set_status("No adapter. Plug in an RTL8812BU with the WinUSB driver (Zadig).");
    return false;
  }
  if (sw == "Requested") {
    set_status("Switching the adapter to USB 3...");
    std::this_thread::sleep_for(std::chrono::seconds(3));
  }
#endif
  set_status("Starting the radio...");
  try {
    g_radio->open(-1);
  } catch (const std::exception &e) {
    KP_LOGE("open failed: %s", e.what());
    if (std::strstr(e.what(), "NOT_SUPPORTED"))  // Windows' own Wi-Fi driver has the adapter
      set_status("The adapter still has its Wi-Fi driver. Give it the WinUSB driver with Zadig (zadig.akeo.ie).");
    else
      set_status(std::string("The radio did not start: ") + e.what());
    return false;
  }
  return true;
}

// The adapter's life and everything asked of the radio, on one thread: open it (again whenever it has died), make
// the radio match g_want, and say twice a second how it is doing.
void worker() {
  using clock = std::chrono::steady_clock;
  bool up = false, scanning = false;
  int sweeping = 0;   // the span's low end (MHz) of the sweep under way for the spectrum view; 0: none
  int tuned = 0;      // the channel the radio was last told to watch (MHz); -1: a scan is choosing it
  int scan_from = 0;  // the channel picked when the scan began: a key since then outranks what the scan finds
  Settings have;
  auto next_try = clock::now();
  for (;;) {
    Settings want;
    bool scan, spectrum;
    {
      std::unique_lock<std::mutex> l(g_m);
      g_cv.wait_for(l, std::chrono::milliseconds(sweeping ? 200 : 500));  // a sweep's graph moves faster
      if (g_quit) break;
      want = g_want;
      scan = g_scan;
      spectrum = g_spectrum;
    }
    int lo, hi;
    span_of(want.band, &lo, &hi);
    if (!up) {
      if (clock::now() < next_try) continue;
      up = connect();
      next_try = clock::now() + std::chrono::seconds(2);
      if (!up) continue;
      have = Settings{};
      tuned = 0;
      have.comb = have.smooth = have.diversity = have.offset = have.rate40 = -1;  // all of it is new to this radio
      sweeping = 0;
      scan = scan || (want.mhz == 0 && !spectrum);
    }
    if (!spectrum) sweeping = 0;  // tuned is 0 since the sweep began: the channel is watched again below
    if (want.comb != have.comb || want.smooth != have.smooth) {
      kp::PictureOpts p;
      p.comb = want.comb;
      p.smooth_lines = want.smooth;
      g_radio->set_picture(p);
    }
    if (want.diversity != have.diversity) g_radio->set_combine(want.diversity);
    bool retune = g_radio->set_offset_tuning(want.offset);
    retune |= g_radio->set_watch_rate(want.rate40 ? 1 : 2);
    if (scan) {
      g_radio->scan(want.mhz * 1e6);
      scanning = true;
      scan_from = want.mhz;
      tuned = -1;
      std::lock_guard<std::mutex> l(g_m);
      g_scan = false;
    } else if (spectrum) {
      if (sweeping != lo) g_radio->sweep(lo * 1e6, hi * 1e6);  // the view opened, or the band moved to another span
      sweeping = lo;
      scanning = false;
      tuned = 0;
    } else if (!scanning && want.mhz && (want.mhz != tuned || retune)) {
      g_radio->watch(want.mhz * 1e6);
      tuned = want.mhz;
    }
    have = want;

    const std::string st = g_radio->status_json();
    if (jbool(st, "dead")) {
      KP_LOGW("the radio stopped (%s): opening it again", jstr(st, "rx_error").c_str());
      set_status("The radio stopped. Starting it again...");
      g_radio->close();
      up = scanning = false;
      std::lock_guard<std::mutex> l(g_m);
      g_show = false;
      continue;
    }
    if (sweeping) {
      Spectrum s = parse_spectrum(g_radio->spectrum_json(lo * 1e6, hi * 1e6));
      std::lock_guard<std::mutex> l(g_m);
      g_spec = std::move(s);
    }
    const std::string mode = jstr(st, "mode");
    if (scanning && mode != "scan") {  // the scan is over: what it tuned is the channel now
      scanning = false;
      const double mhz = jnum(st, "watch_hz") / 1e6;
      std::lock_guard<std::mutex> l(g_m);
      if (mhz > 0 && g_want.mhz == scan_from) {  // ... unless a key picked another meanwhile: that one is tuned next
        // The nearest channel within 6 MHz, the band in use winning a tie: F8 and R7 share 5880 (Settings.kt:
        // Channels.nearest). On none, the frequency itself.
        g_want.mhz = static_cast<int>(std::lround(mhz));
        double best = 6;
        for (int b = 0; b < 6; b++)
          for (int c : kMhz[(want.band + b) % 6])
            if (std::abs(c - mhz) < best - 0.01) {
              best = std::abs(c - mhz);
              g_want.band = (want.band + b) % 6;
              g_want.mhz = c;
            }
        tuned = g_want.mhz;  // the scan's own tune stays: no retune for a channel a few MHz from it
        save(g_want);
      }
    }
    const bool locked = mode == "watch" && jbool(st, "locked");
    char line[256];
    if (mode == "scan")
      std::snprintf(line, sizeof line, "Scanning... %d / %d", static_cast<int>(jnum(st, "scan_step")),
                    static_cast<int>(jnum(st, "scan_steps")));
    else if (sweeping)
      std::snprintf(line, sizeof line, "Spectrum %d - %d MHz, %s.   Click a channel to watch it, P goes back to the picture.",
                    lo, hi, kBandNames[want.band]);
    else if (!want.mhz)
      std::snprintf(line, sizeof line, "No video found. S scans again, 1-8 picks a channel.");
    else
      std::snprintf(line, sizeof line, "%s   %s   SNR %.0f dB   %.0f fps   %s, %.0f MS/s%s",
                    channel_name(want.mhz, want.band).c_str(), locked ? jstr(st, "std").c_str() : "NO SIGNAL",
                    jnum(st, "snr_db"), jnum(st, "fps"), jbool(st, "usb3") ? "USB 3" : "USB 2",
                    jnum(st, "watch_msps"), jbool(st, "fallback") ? " (fell back)" : "");
    {
      std::lock_guard<std::mutex> l(g_m);
      g_show = locked;
    }
    set_status(line);
  }
  g_radio->close();
}

// ---- the window ----
// The spectrum view's graph is the window less these edges; the channels are marked in the bottom one.
const int kSpecL = 12, kSpecR = 56, kSpecT = 64, kSpecB = 56;
int spec_x(double mhz, int W, int lo, int hi) { return kSpecL + static_cast<int>((mhz - lo) * (W - kSpecL - kSpecR) / (hi - lo)); }

void draw_spectrum(HDC dc, int W, int H, const Spectrum &sp, int band, int mhz) {
  int lo, hi;
  span_of(band, &lo, &hi);
  const int top = kSpecT, bottom = H - kSpecB;
  if (bottom - top < 40 || W < 200) return;
  // the scale: at least 30 dB, else the strongest carrier and a little room, in steps of 10 (SpectrumView.kt)
  double peak = 0;
  for (const auto &c : sp.carriers) peak = std::max(peak, c.snr);
  const double floor_db = -5, top_db = std::min(std::max(std::ceil((peak + 4) / 10) * 10, 30.0), 60.0);
  const auto y_of = [&](double db) {
    return bottom - static_cast<int>(std::min(std::max((db - floor_db) / (top_db - floor_db), 0.0), 1.0) * (bottom - top));
  };
  const auto x_of = [&](double m) { return std::min(std::max(spec_x(m, W, lo, hi), kSpecL), W - kSpecR); };
  const auto text = [dc](int x, int y, COLORREF c, const std::string &s, UINT align = TA_LEFT) {
    SetTextColor(dc, c);
    SetTextAlign(dc, align);
    TextOutA(dc, x, y, s.c_str(), static_cast<int>(s.size()));
    SetTextAlign(dc, TA_LEFT);
  };
  const auto fill = [dc](int x0, int y0, int x1, int y1, COLORREF c) {
    const RECT r{x0, y0, x1, y1};
    SetDCBrushColor(dc, c);
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
  };
  SetBkMode(dc, TRANSPARENT);
  SelectObject(dc, GetStockObject(DC_PEN));
  SelectObject(dc, GetStockObject(DC_BRUSH));

  // what sweeps have recognised: a band behind the graph, named along the top (Wi-Fi blue, digital video orange)
  for (const auto &s : sp.signals) {
    fill(x_of(s.lo), top, x_of(s.hi), bottom, s.wifi ? RGB(16, 24, 48) : RGB(56, 32, 8));
    text((x_of(s.lo) + x_of(s.hi)) / 2, top - 18, s.wifi ? RGB(110, 150, 255) : RGB(255, 160, 60), s.label, TA_CENTER);
  }
  if (sp.at > 0) fill(x_of(sp.at - sp.at_width / 2), top, x_of(sp.at + sp.at_width / 2), bottom, RGB(28, 28, 28));  // the step now
  for (double db = 0; db <= top_db; db += 10) {
    fill(kSpecL, y_of(db), W - kSpecR, y_of(db) + 1, RGB(48, 48, 48));
    text(W - kSpecR + 6, y_of(db) - 8, RGB(140, 140, 140), std::to_string(static_cast<int>(db)) + " dB");
  }
  // the spectrum, filled down to the floor
  std::vector<POINT> pts{{kSpecL, bottom}};
  for (size_t i = 0; i < sp.db.size(); i++) {
    const double m = sp.first + i * sp.bin;
    if (m < lo || m > hi) continue;
    pts.push_back({spec_x(m, W, lo, hi), std::isnan(sp.db[i]) ? bottom : y_of(sp.db[i])});
  }
  pts.push_back({W - kSpecR, bottom});
  SetDCPenColor(dc, RGB(90, 220, 120));
  SetDCBrushColor(dc, RGB(20, 90, 45));
  Polygon(dc, pts.data(), static_cast<int>(pts.size()));
  for (const auto &c : sp.carriers) {  // each carrier's frequency and strength over its peak
    char b[40];
    std::snprintf(b, sizeof b, "%.0f  %.0f dB", c.mhz, c.snr);
    text(x_of(c.mhz), std::max(y_of(c.snr) - 20, top), RGB(255, 255, 255), b, TA_CENTER);
  }
  // the band's channels under the graph: one with a carrier on it lit, the chosen one boxed
  for (int i = 0; i < 8; i++) {
    const int ch = kMhz[band][i], x = spec_x(ch, W, lo, hi);
    bool lit = false;
    for (const auto &c : sp.carriers) lit |= c.kind.empty() && std::abs(c.mhz - ch) <= 8;
    const COLORREF col = lit ? RGB(255, 220, 60) : RGB(150, 150, 150);
    if (ch == mhz) {
      SetDCPenColor(dc, RGB(255, 255, 255));
      SetDCBrushColor(dc, RGB(60, 60, 60));
      Rectangle(dc, x - 18, bottom + 8, x + 18, bottom + 46);
    }
    fill(x, bottom, x + 1, bottom + 8, col);
    text(x, bottom + 10, col, std::string(1, kBands[band]) + std::to_string(i + 1), TA_CENTER);
    text(x, bottom + 26, col, std::to_string(ch), TA_CENTER);
  }
}

void draw(HDC dc, int W, int H, bool osd) {
  const RECT all{0, 0, W, H};
  FillRect(dc, &all, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
  {
    std::unique_lock<std::mutex> l(g_m);
    if (g_spectrum) {
      const Spectrum sp = g_spec;
      const Settings s = g_want;
      l.unlock();
      draw_spectrum(dc, W, H, sp, s.band, s.mhz);
    }
  }
  // the picture copied out, so that the decode thread never waits for the scaling below (the window's thread only)
  static std::vector<uint32_t> px;
  int fw = 0, fh = 0;
  bool wide;
  std::string status;
  {
    std::lock_guard<std::mutex> l(g_m);
    if (g_show && g_fw && !g_spectrum) {
      px = g_px;
      fw = g_fw;
      fh = g_fh;
    }
    wide = g_want.wide;
    status = g_status;
  }
  if (fw) {
    const double aspect = wide ? 16.0 / 9 : 4.0 / 3;
    int w = W, h = static_cast<int>(W / aspect);
    if (h > H) h = H, w = static_cast<int>(H * aspect);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = fw;
    bi.bmiHeader.biHeight = -fh;  // line 0 first
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    // ponytail: GDI scales the picture on the CPU, a whole frame at a time. The app's renderer (render/, OpenGL
    // ES 3, strips straight to the screen) through ANGLE is the upgrade if this costs frames or the delay matters.
    SetStretchBltMode(dc, HALFTONE);
    StretchDIBits(dc, (W - w) / 2, (H - h) / 2, w, h, 0, 0, fw, fh, px.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
  }
  if (!osd) return;
  SetBkMode(dc, TRANSPARENT);
  for (int pass = 0; pass < 2; pass++) {  // a black shadow under white letters: readable on any picture
    SetTextColor(dc, pass ? RGB(255, 255, 255) : RGB(0, 0, 0));
    RECT r{pass ? 12 : 13, pass ? 10 : 11, W, H};
    DrawTextA(dc, status.c_str(), -1, &r, DT_NOPREFIX | DT_SINGLELINE);
  }
}

bool write_bmp(const char *path) {
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  const int W = rc.right, H = rc.bottom;
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = W;
  bi.bmiHeader.biHeight = H;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  void *bits = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HGDIOBJ old = SelectObject(dc, bmp);
  draw(dc, W, H, true);
  GdiFlush();
  BITMAPFILEHEADER fh{};
  fh.bfType = 0x4d42;
  fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
  fh.bfSize = fh.bfOffBits + static_cast<DWORD>(W) * H * 4;
  FILE *f = std::fopen(path, "wb");
  const bool ok = f && std::fwrite(&fh, sizeof fh, 1, f) == 1 && std::fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f) == 1 &&
                  std::fwrite(bits, 4, static_cast<size_t>(W) * H, f) == static_cast<size_t>(W) * H;
  if (f) std::fclose(f);
  SelectObject(dc, old);
  DeleteObject(bmp);
  DeleteDC(dc);
  return ok;
}

// ---- the menu: the bar under the title, and the same on a right click (all there is in full screen) ----
// An item's id is the key that does the same (on_key), but for the bands, which have no key each.
const WPARAM kBandId = 0x1000;
HMENU g_bar, g_popup;

HMENU make_menu(bool popup) {
  HMENU top = popup ? CreatePopupMenu() : CreateMenu();
  HMENU m = CreatePopupMenu();
  AppendMenuA(m, MF_STRING, 'S', "Scan\tS");
  AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
  for (int i = 0; i < 8; i++) AppendMenuA(m, MF_STRING, '1' + i, "");  // named as it opens: update_menu
  AppendMenuA(top, MF_POPUP, reinterpret_cast<UINT_PTR>(m), "Channel");
  m = CreatePopupMenu();
  for (int b = 0; b < 6; b++) AppendMenuA(m, MF_STRING, kBandId + b, kBandNames[b]);
  AppendMenuA(top, MF_POPUP, reinterpret_cast<UINT_PTR>(m), "Band");
  m = CreatePopupMenu();
  AppendMenuA(m, MF_STRING, 'C', "Comb filter\tC");
  AppendMenuA(m, MF_STRING, 'L', "Smooth lines\tL");
  AppendMenuA(top, MF_POPUP, reinterpret_cast<UINT_PTR>(m), "Picture");
  m = CreatePopupMenu();
  AppendMenuA(m, MF_STRING, 'D', "Diversity\tD");
  AppendMenuA(m, MF_STRING, 'T', "Tune beside the channel\tT");
  AppendMenuA(m, MF_STRING, 'M', "40 MS/s\tM");
  AppendMenuA(top, MF_POPUP, reinterpret_cast<UINT_PTR>(m), "Signal");
  m = CreatePopupMenu();
  AppendMenuA(m, MF_STRING, 'P', "Spectrum\tP");
  AppendMenuA(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuA(m, MF_STRING, 'W', "16:9 widescreen\tW");
  AppendMenuA(m, MF_STRING, 'H', "Status line\tH");
  AppendMenuA(m, MF_STRING, VK_F11, "Full screen\tF11");
  AppendMenuA(top, MF_POPUP, reinterpret_cast<UINT_PTR>(m), "View");
  return top;
}

// A menu is about to open: its marks and channel names, from what is set now (a scan may have changed it).
void update_menu(HWND h, HMENU m) {
  Settings s;
  bool spectrum;
  {
    std::lock_guard<std::mutex> l(g_m);
    s = g_want;
    spectrum = g_spectrum;
  }
  CheckMenuItem(m, 'P', spectrum ? MF_CHECKED : MF_UNCHECKED);
  const auto mark = [m](WPARAM id, bool on) { CheckMenuItem(m, static_cast<UINT>(id), on ? MF_CHECKED : MF_UNCHECKED); };
  for (int i = 0; i < 8; i++) {  // items that are not in this menu are left alone by both calls
    const std::string name = channel_name(kMhz[s.band][i], s.band) + "\t" + std::to_string(i + 1);
    ModifyMenuA(m, '1' + i, MF_STRING, '1' + i, name.c_str());
    mark('1' + i, kMhz[s.band][i] == s.mhz);
  }
  for (int b = 0; b < 6; b++) mark(kBandId + b, b == s.band);
  mark('C', s.comb);
  mark('L', s.smooth);
  mark('D', s.diversity);
  mark('T', s.offset);
  mark('M', s.rate40);
  mark('W', s.wide);
  mark('H', g_osd);
  mark(VK_F11, !(GetWindowLongA(h, GWL_STYLE) & WS_OVERLAPPEDWINDOW));
}

void toggle_fullscreen(HWND h) {
  static WINDOWPLACEMENT was{sizeof was};
  const LONG style = GetWindowLongA(h, GWL_STYLE);
  SetMenu(h, style & WS_OVERLAPPEDWINDOW ? nullptr : g_bar);
  if (style & WS_OVERLAPPEDWINDOW) {
    MONITORINFO mi{sizeof mi};
    GetWindowPlacement(h, &was);
    GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLongA(h, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
  } else {
    SetWindowLongA(h, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(h, &was);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
  }
}

// A key: change g_want (the worker makes the radio match) and keep it.
void on_key(HWND h, WPARAM key) {
  if (key == 'F' || key == VK_F11) return toggle_fullscreen(h);
  if (key == VK_ESCAPE) {
    if (!(GetWindowLongA(h, GWL_STYLE) & WS_OVERLAPPEDWINDOW)) toggle_fullscreen(h);
    return;
  }
  std::unique_lock<std::mutex> l(g_m);
  Settings &s = g_want;
  int ch = -1;  // the channel in its band, if it is on one
  for (int i = 0; i < 8; i++)
    if (kMhz[s.band][i] == s.mhz) ch = i;
  if (key >= '1' && key <= '8') s.mhz = kMhz[s.band][key - '1'];
  else if (key == VK_LEFT) s.mhz = kMhz[s.band][(std::max(ch, 0) + 7) % 8];
  else if (key == VK_RIGHT) s.mhz = kMhz[s.band][(ch + 1) % 8];
  else if (key == VK_UP || key == VK_DOWN || key == 'B') {
    s.band = (s.band + (key == VK_UP ? 5 : 1)) % 6;
    s.mhz = kMhz[s.band][std::max(ch, 0)];
  } else if (key >= kBandId && key < kBandId + 6) {
    s.band = static_cast<int>(key - kBandId);
    s.mhz = kMhz[s.band][std::max(ch, 0)];
  } else if (key == 'S') g_scan = true, g_spectrum = false;
  else if (key == 'P') {
    g_spectrum = !g_spectrum;
    g_spec = Spectrum{};
  }
  else if (key == 'C') s.comb ^= 1;
  else if (key == 'L') s.smooth ^= 1;
  else if (key == 'D') s.diversity ^= 1;
  else if (key == 'T') s.offset ^= 1;
  else if (key == 'M') s.rate40 ^= 1;
  else if (key == 'W') s.wide ^= 1;
  else if (key == 'H') g_osd = !g_osd;
  else return;
  const Settings now = s;
  l.unlock();
  save(now);
  g_cv.notify_one();
  InvalidateRect(h, nullptr, FALSE);
}

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
  case WM_APP: {  // the status changed
    std::string s;
    {
      std::lock_guard<std::mutex> l(g_m);
      s = "fpvDROID - " + g_status;
    }
    SetWindowTextA(h, s.c_str());
    InvalidateRect(h, nullptr, FALSE);
    return 0;
  }
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT: {  // through a bitmap of the window's size, so that nothing flickers
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(mem, bmp);
    draw(mem, rc.right, rc.bottom, g_osd);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
    return 0;
  }
  case WM_KEYDOWN:  // a key held down repeats: only the arrows may (lp bit 30: it was down already)
    if (!(lp & 1 << 30) || (wp >= VK_LEFT && wp <= VK_DOWN)) on_key(h, wp);
    return 0;
  case WM_COMMAND:
    on_key(h, LOWORD(wp));
    return 0;
  case WM_INITMENUPOPUP:
    update_menu(h, reinterpret_cast<HMENU>(wp));
    return 0;
  case WM_RBUTTONUP: {
    POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
    ClientToScreen(h, &p);
    SetForegroundWindow(h);  // or a click elsewhere does not close it
    TrackPopupMenu(g_popup, TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
    return 0;
  }
  case WM_LBUTTONDOWN: {  // the spectrum view: a click on a channel's mark, or over it in the graph, watches it
    RECT rc;
    GetClientRect(h, &rc);
    int pick = -1;
    {
      std::lock_guard<std::mutex> l(g_m);
      if (!g_spectrum) return 0;
      int lo, hi, best = 20;  // px
      span_of(g_want.band, &lo, &hi);
      for (int i = 0; i < 8; i++) {
        const int d = std::abs(spec_x(kMhz[g_want.band][i], rc.right, lo, hi) - static_cast<short>(LOWORD(lp)));
        if (d < best) best = d, pick = i;
      }
      if (pick >= 0) g_spectrum = false;
    }
    if (pick >= 0) on_key(h, '1' + pick);
    return 0;
  }
  case WM_LBUTTONDBLCLK:
    toggle_fullscreen(h);
    return 0;
  case WM_TIMER:  // --shot
    KillTimer(h, 1);
    if (!write_bmp(g_shot)) KP_LOGE("--shot: could not write the file");
    DestroyWindow(h);
    return 0;
  case WM_DESTROY:
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcA(h, msg, wp, lp);
}

}  // namespace

int main(int argc, char **argv) {
  const char *shot = nullptr;
  double shot_s = 5;
  for (int i = 1; i < argc; i++)
    if (!std::strcmp(argv[i], "--shot") && i + 1 < argc) {
      g_shot = shot = argv[++i];
      if (i + 1 < argc) shot_s = std::atof(argv[++i]);
    } else if (!std::strcmp(argv[i], "--spectrum")) g_spectrum = true;  // start in the spectrum view
    else if (!std::strcmp(argv[i], "-v")) kp::set_log_debug(true);

  const char *appdata = std::getenv("APPDATA");
  const std::string dir = appdata ? appdata : ".";
  g_ini = dir + "\\fpvdroid.ini";
  if (!shot) std::freopen((dir + "\\fpvdroid.log").c_str(), "w", stderr);  // a window has no console to log to
  std::setvbuf(stderr, nullptr, _IOLBF, 512);
  if (!shot)  // the self-check starts from the defaults, and scans
    for (const auto &k : kKeys) g_want.*k.field = GetPrivateProfileIntA("fpvdroid", k.name, g_want.*k.field, g_ini.c_str());
  g_want.band = std::min(std::max(g_want.band, 0), 5);

  SetProcessDPIAware();
  WNDCLASSA wc{};
  wc.style = CS_DBLCLKS | CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = wndproc;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
  wc.lpszClassName = "fpvdroid";
  RegisterClassA(&wc);
  RECT r{0, 0, 960, 720};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
  g_bar = make_menu(false);
  g_popup = make_menu(true);
  g_hwnd = CreateWindowA("fpvdroid", "fpvDROID", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                         r.bottom - r.top, nullptr, g_bar, wc.hInstance, nullptr);
  if (shot) SetTimer(g_hwnd, 1, static_cast<UINT>(shot_s * 1000), nullptr);
  ShowWindow(g_hwnd, SW_SHOW);

  g_radio = std::make_unique<kp::Radio>(on_frame);
  std::thread radio(worker);
  MSG msg;
  while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageA(&msg);
  }
  {
    std::lock_guard<std::mutex> l(g_m);
    g_quit = true;
  }
  g_cv.notify_one();
  radio.join();
  return 0;
}
