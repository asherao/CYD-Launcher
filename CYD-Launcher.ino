// ============================================================================
//  CYD-Launcher v1.15
//  Board: ESP32-2432S028R (Cheap Yellow Display, 2.8" resistive, dual USB)
//  Dark text-only menu, page system (no scrolling), any of the four
//  screen rotations (Options -> Rotation, calibration stored per rotation).
//
//  Apps live on SD under /CYD-Launcher/<AppFolder>/app.bin (+ optional
//  meta.txt with name= / version= lines). Tapping an app sanity-checks it,
//  copies it into the next OTA partition with the Update library, and
//  reboots into it. Restarting the device returns to this launcher when
//  the app carries the return snippet (see README -- OTA rollback does
//  not engage on the Arduino core 2.0.17 bootloader).
//
//  IDE: ESP32 Dev Module, Partition Scheme "Minimal SPIFFS (1.9MB APP
//  with OTA)" REQUIRED, ESP32 core 2.0.17, TFT_eSPI with the User_Setup
//  from ../setups/ copied over libraries/TFT_eSPI/User_Setup.h.
// ============================================================================
#include <SPI.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <SD.h>
#include <FS.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>

#define FW_VERSION "1.15"
#define SD_CS_PIN 5
// v1.2: web uploads stream to this staging file first; name/version/folder
// are only parsed after the file has arrived (since v1.13 the hidden PIN
// and file-size fields precede the file field, so those two are known at
// file start). It lives at the root of /CYD-Launcher/ -- not in a
// subfolder -- so scanApps() never lists it as an app.
#define STAGING_PATH "/CYD-Launcher/~staging.tmp"
#define BACKLIGHT_PIN 21
// CYD on-board RGB LED (common-anode: LOW lights it, HIGH is off).
// v1.14 (#11): the sketch never drove these pins before, so the LED
// glowed on its own; it is now held off, with an opt-in slow flash
// during web uploads.
#define LED_R_PIN 4
#define LED_G_PIN 16
#define LED_B_PIN 17
#define BOOT_BTN_PIN 0
#define TOUCH_CLK_PIN 25
#define TOUCH_MOSI_PIN 32
#define TOUCH_MISO_PIN 39
#define TOUCH_CS_PIN 33
#define TOUCH_IRQ_PIN 36

#define HEADER_H 34
#define ROW_H 42
#define FOOTER_H 36
// v1.14 (#10): screen size is a RUNTIME value now -- applyRotation()
// sets SCR_W / SCR_H from tft.width() / tft.height() for the saved
// rotation (portrait 240x320, landscape 320x240), and rowsPerPage()
// derives from the live height. They used to be fixed defines.

// Dark palette (RGB565)
#define COL_BG     0x10A2
#define COL_HDR    0x2124
#define COL_ROW    0x10A2
#define COL_SEP    0x31A6
#define COL_TEXT   0xFFFF
#define COL_DIM    0x9CF3
#define COL_ACCENT 0x6D3D
#define COL_OK     0x4E69
#define COL_WARN   0xFD20
#define COL_ERR    0xF986
#define COL_KEY    0x31A6
#define COL_FIELD  0x2124

#define MAX_APPS 32
#define MAX_WIFI 6
#define MAX_SCAN 24

// ---- structs/classes BEFORE the first function definition (Arduino rule) --
struct AppInfo {
  char folder[40];
  char name[48];
  char version[20];
  uint32_t size;
  bool failed;
  bool badBin;           // v1.15 (#19): scan-time check -- can never launch
  uint32_t lastLaunch;   // v1.7: launch-counter value of the last launch (0 = never)
};

struct WifiCred {
  char ssid[33];
  char pass[65];
};

enum ScreenState {
  SCR_MENU, SCR_WIFI_LIST, SCR_WIFI_PASS, SCR_UPLOAD_INFO,
  SCR_SYSTEM, SCR_LAUNCHING, SCR_NO_SD, SCR_MESSAGE, SCR_SEARCHING,
  SCR_ROTATION, SCR_ROT_CONFIRM, SCR_REPAIR_CONFIRM
};

// WiFi-password keyboard: one key on the shared unit grid (see kbRowKeys).
enum KbAction { KBA_CHAR = 0, KBA_SHIFT, KBA_BACK, KBA_MODE, KBA_SPACE, KBA_CLEAR };
struct KbKey {
  float u;        // start position, in units (10 units = full row width)
  float span;     // width, in units
  char ch;        // character for KBA_CHAR keys, else 0
  int action;     // KbAction
};

// ---- globals ABOVE their first use (Arduino rule) ---------------------------
TFT_eSPI tft = TFT_eSPI();
Preferences prefs;
WebServer server(80);

ScreenState screenState = SCR_MENU;
bool needRedraw = true;

AppInfo apps[MAX_APPS];
int appCount = 0;
uint32_t totalAppBytes = 0;
int menuPage = 0;
bool sdOk = false;

WifiCred wifiCreds[MAX_WIFI];
int wifiCount = 0;
int lastGoodWifi = 0;
bool wifiConnected = false;
bool serverStarted = false;

char scanSsid[MAX_SCAN][33];
int scanRssi[MAX_SCAN];
int scanEnc[MAX_SCAN];
int scanCount = 0;
int wifiListPage = 0;
// v1.2: async WiFi scan state. scanNetworks(true) runs in the background;
// loop() polls scanComplete() and animates the SCR_SEARCHING screen.
bool scanInProgress = false;
unsigned long scanStartMs = 0;
unsigned long scanAnimMs = 0;

char passSsid[33] = "";
char passBuf[65] = "";
bool kbForName = false;   // v1.15 (#21): the keyboard edits the device name, not a WiFi password
bool passShow = false;
bool kbShift = false;
bool kbSymbols = false;

char msgTitle[32] = "";
char msgBody[256] = "";
ScreenState msgReturn = SCR_MENU;
int noSdBtnY = 220;               // set by drawNoSd(), used by its tap handler
int noSdTopY = 268;               // v1.7: second No-SD button ("Top page")

// v1.7: sort mode, launch recency, options paging, device rename.
int sortMode = 0;                 // 0 = Name (order.txt + alphabetical), 1 = Recent
int holdMs = 3000;                // v1.10: firm-tap hold time to launch; 0 = plain tap
const int HOLD_PRESETS[] = {0, 500, 1000, 2000, 3000, 5000};
uint32_t launchCounter = 0;       // persisted in NVS ("lcCtr")
char lastAppFolder[40] = "";      // folder of the most recently launched app
int optionsPage = 0;
char deviceName[25] = "CYD-Launcher";   // shown as the front-page title
char mdnsHost[25] = "cyd-launcher";     // derived from deviceName

char sessionPin[8] = "";
// v1.11 web security: the browser cookie holds a RANDOM SESSION TOKEN,
// never the PIN itself. A token lives 30 minutes. Wrong-PIN guesses are
// counted; at 5 the web locks, and ONLY a power reset clears the lock
// (the state is RAM-only on purpose -- it is never written to NVS).
char sessionToken[20] = "";
unsigned long tokenIssuedMs = 0;
int pinFailCount = 0;
bool pinLocked = false;
int sessionUploads = 0;

int brightnessPct = 100;          // 100 / 70 / 40
unsigned long lastTouchMs = 0;
int lastClockMinute = -1;

float calCoef[6] = {0, 0, 0, 0, 0, 0};
int SCR_W = 240;   // v1.14: runtime, set by applyRotation()
int SCR_H = 320;
int rowsPerPage() {
  int r = (SCR_H - HEADER_H - FOOTER_H) / ROW_H;
  return r < 1 ? 1 : r;
}
bool calValid = false;

// Pending web-upload state (upload -> optional older-version confirm)
char upFolder[40] = "";
char upName[48] = "";
char upVersion[20] = "";
bool upPendingConfirm = false;
bool upIsReplace = false;
uint32_t upBytes = 0;
bool upBadMagic = false;
// v1.2 staging flow: upFolder/upName/upVersion are filled in by the POST
// handler (after all form fields are parsed), NOT at file start.
bool upFileSeen = false;          // a file upload actually started
char upReplaceFolder[40] = "";    // replace target, from the ?app= URL arg

// Self-update state
// v1.11: launcher self-update over the web was REMOVED at the user's
// direction -- updating the Launcher itself is done physically, over USB.

// v1.1 uploading overlay: flags/counters are set ONLY inside web upload
// callbacks (no TFT calls there); loop() draws the overlay from these.
bool upActive = false;
char upOverlayName[48] = "";
unsigned long upOverlayMs = 0;
bool upOverlayReset = true;   // v1.11: next drawUploading() paints the statics once
bool upPinRejected = false;   // v1.13 (#7): PIN already known-bad at upload start -- no overlay
bool upBadName = false;       // v1.15 (#14): file name is not <Sketch>.ino.bin -- rejected at start
bool upAborted = false;       // v1.14 (#13): Abort tapped on the CYD -- chunks are discarded
int uiRotation = 0;           // v1.14 (#10): saved TFT rotation 0..3 (NVS "rot")
int calRot = 0;               // v1.14: rotation the loaded calCoef belongs to
bool ledFlash = false;        // v1.14 (#11): flash the LED during uploads (NVS "ledFlash")
unsigned long ledLastToggle = 0;
bool ledOn = false;
int pendingRot = -1;          // v1.14: rotation pick awaiting confirm
int prevRot = 0;              // v1.14: rotation to revert to on confirm timeout
unsigned long rotConfirmUntil = 0;
uint32_t upTotalBytes = 0;    // v1.13 (#8): file size sent ahead of the file (0 = unknown)


// ---- prototypes (no default arguments) --------------------------------------
void saveSettings();
void exportSettings();   // v1.15 (#17)
void loadSettings();
void loadCalFor(int rot);
void applyRotation();
void checkBootNext();
void ledAllOff();
void ledService();
void applyBacklight();
uint32_t folderHash(const char *s);
void nvsKey(char *out, const char *prefix, const char *folder);
bool getFailedFlag(const char *folder);
void setFailedFlag(const char *folder, bool v);
uint32_t getLastLaunch(const char *folder);
void setLastLaunch(const char *folder, uint32_t v);
void deriveMdnsHost();
void humanBytes(uint64_t bytes, char *out, int len);
int optionsRowCount();
int optionsPages();
void touchBegin();
void touchEnd();
uint16_t touchReadChannel(uint8_t cmd);
int touchPressureZ();
bool touchRawSample(uint16_t &rx, uint16_t &ry);
bool touchRawMedian(uint16_t &rx, uint16_t &ry);
bool touchPressed();
bool readTouch(int &sx, int &sy);
bool solveAxis(const float r[3][2], const float s[3], float out[3]);
void printCentered(int y, const char *text, uint8_t font, uint16_t col, uint16_t bg);
void printCenteredFit(int y, const char *text, uint16_t col, uint16_t bg);
void truncateToWidth(char *io, int maxW, uint8_t font);
void runCalibration();
void drawHeader(const char *title);
void drawFooter(int page, int pages);
void drawTextRow(int slot, const char *main, const char *right);
int drawWrapped(int x, int y, int w, const char *text, uint16_t col);
void showMessage(const char *title, const char *body, ScreenState back);
void drawMenu();
void drawWifiList();
void drawSearching();
void drawWifiFooter(int page, int pages);
void drawWifiPass();
void drawUploadInfo();
void drawSystem();
void drawRotation();
void drawRotConfirm();
void drawNoSd();
void drawMessageScreen();
void drawCurrent();
void drawUploading();
int kbRowKeys(int row, KbKey *out);
String clockText();
void parseMeta(const char *folder, AppInfo &a);
int orderIndexOf(const char *folder);
void scanApps();
bool mountSd();
void loadWifiCreds();
void saveWifiCred(const char *ssid, const char *pass);
bool tryConnect(const char *ssid, const char *pass, unsigned long timeoutMs);
void startServices();
bool connectSavedWifi();
void startWifiScan();
void finishScan(int n);
bool sanityCheckBin(const char *path, uint32_t &sizeOut, char *reason, int reasonLen);
void launchApp(int idx);
void drawLaunching(const char *name, int pct);
bool pinOk();
bool pinCookieOk();
void handleSetPin();
void webPageHead(String &h, const char *title);
void webPageFoot(String &h);
void sendBackToRoot();
void sendPinError();
void finalizeUpload();
void handleRoot();
void handleUploadPost();
void handleUploadFile();
void handleReplacePost();
void handleUploadConfirm();
void handleDownload();
void handleDeleteGet();
void handleDeletePost();
void handleRename();
void handleOrder();
void handleSnippet();
void handleSnippetText();
void handleCheckAll();
void handleRenameDevice();
void handleHoldSetting();
const char *holdLabel(int ms);
void setupServer();
void kbHitTest(int x, int y);
void handleMenuTap(int x, int y);
void handleWifiListTap(int x, int y);
void handleSystemTap(int x, int y);
void handleTouch(int x, int y);
void setup();
void loop();

// ============================================================================
//  Settings (NVS namespace "launcher")
// ============================================================================
void saveSettings() {
  prefs.begin("launcher", false);
  prefs.putInt("bright", brightnessPct);
  prefs.putInt("sortMode", sortMode);
  prefs.putInt("holdMs", holdMs);
  prefs.putBool("ledFlash", ledFlash);   // v1.14 (#11)
  prefs.putInt("rot", uiRotation);       // v1.14 (#10)
  prefs.end();
  exportSettings();   // v1.15 (#17): keep the SD copy in step
}

// ============================================================================
//  v1.15 (#17): SD-first settings. The Launcher's settings live in
//  /CYD-Launcher/settings.txt on the SD card; NVS stays the runtime
//  store and the fallback when no card is present at boot. At boot
//  (after the SD scan) an existing settings.txt is imported INTO NVS
//  and the in-RAM values are reloaded from it, so the SD copy wins;
//  with no settings.txt yet, the current NVS settings are exported
//  (first-run migration). Every settings write path also exports, so
//  the file stays current -- which is what makes a Wi-Fi Repair (#16)
//  cheap: after an NVS erase, the next boot restores everything from
//  SD. EXCEPTION: touch calibration stays NVS-only -- it is needed
//  before the SD card is mounted (and for the No-SD screen), exactly
//  the case SD storage cannot serve. String values are percent-escaped
//  for '%', '=' and newlines so any SSID/password survives the
//  key=value format. A PIN is never stored here at all (it is per-boot
//  RAM only); anything PIN-like elsewhere is stored as a hash.
// ============================================================================
String escSetting(const String &v) {
  String o;
  for (unsigned int i = 0; i < v.length(); i++) {
    char c = v.charAt(i);
    if (c == '%') o += "%25";
    else if (c == '=') o += "%3D";
    else if (c == '\n') o += "%0A";
    else if (c == '\r') o += "%0D";
    else o += c;
  }
  return o;
}

String unescSetting(const String &v) {
  String o;
  for (unsigned int i = 0; i < v.length(); i++) {
    if (v.charAt(i) == '%' && i + 2 < v.length()) {
      String hex = v.substring(i + 1, i + 3);
      o += (char)strtol(hex.c_str(), NULL, 16);
      i += 2;
    } else o += v.charAt(i);
  }
  return o;
}

void exportSettings() {
  if (!sdOk) return;
  File f = SD.open("/CYD-Launcher/settings.txt", FILE_WRITE);
  if (!f) return;
  prefs.begin("launcher", true);
  static const char *ik[] = { "bright", "sortMode", "holdMs", "rot", "lastGood",
                              "lcCtr", "expectRet", "launchEpoch", "streak" };
  for (unsigned int i = 0; i < sizeof(ik) / sizeof(ik[0]); i++)
    if (prefs.isKey(ik[i])) f.printf("%s=%d\n", ik[i], (int)prefs.getInt(ik[i]));
  if (prefs.isKey("ledFlash")) f.printf("ledFlash=%d\n", prefs.getBool("ledFlash") ? 1 : 0);
  static const char *sk[] = { "lastApp", "devName", "streakApp" };
  for (unsigned int i = 0; i < sizeof(sk) / sizeof(sk[0]); i++)
    if (prefs.isKey(sk[i])) {
      String v = prefs.getString(sk[i]);
      f.printf("%s=%s\n", sk[i], escSetting(v).c_str());
    }
  for (int i = 0; i < MAX_WIFI; i++) {
    char ks[8], kp[8];
    snprintf(ks, sizeof(ks), "w%ds", i);
    snprintf(kp, sizeof(kp), "w%dp", i);
    if (prefs.isKey(ks)) { String v = prefs.getString(ks); f.printf("%s=%s\n", ks, escSetting(v).c_str()); }
    if (prefs.isKey(kp)) { String v = prefs.getString(kp); f.printf("%s=%s\n", kp, escSetting(v).c_str()); }
  }
  prefs.end();
  // Per-app bookkeeping, keyed by folder name in the file (converted
  // back to the hashed NVS keys on import). Values are read FRESH
  // from NVS, not from apps[], so a flag changed this boot exports
  // correctly even before the next scan.
  for (int i = 0; i < appCount; i++) {
    f.printf("ff.%s=%d\n", apps[i].folder, getFailedFlag(apps[i].folder) ? 1 : 0);
    f.printf("L.%s=%u\n", apps[i].folder, (unsigned)getLastLaunch(apps[i].folder));
  }
  f.close();
}

// Returns true when a settings.txt existed and was imported into NVS.
bool importSettingsFromSd() {
  if (!sdOk) return false;
  File f = SD.open("/CYD-Launcher/settings.txt", FILE_READ);
  if (!f) return false;
  prefs.begin("launcher", false);
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String key = line.substring(0, eq);
    String val = unescSetting(line.substring(eq + 1));
    if (key.startsWith("ff.")) {
      char k[16]; nvsKey(k, "ff", key.c_str() + 3);
      prefs.putBool(k, val.toInt() != 0);
    } else if (key.startsWith("L.")) {
      char k[16]; nvsKey(k, "L", key.c_str() + 2);
      prefs.putInt(k, (int)val.toInt());
    } else if (key == "ledFlash") {
      prefs.putBool("ledFlash", val.toInt() != 0);
    } else if (key == "bright" || key == "sortMode" || key == "holdMs" || key == "rot" ||
               key == "lastGood" || key == "lcCtr" || key == "expectRet" ||
               key == "launchEpoch" || key == "streak") {
      prefs.putInt(key.c_str(), (int)val.toInt());
    } else if (key == "lastApp" || key == "devName" || key == "streakApp" ||
               (key.length() == 3 && key.charAt(0) == 'w' &&
                key.charAt(1) >= '0' && key.charAt(1) < (char)('0' + MAX_WIFI) &&
                (key.charAt(2) == 's' || key.charAt(2) == 'p'))) {
      prefs.putString(key.c_str(), val);
    }
    // Unknown keys are ignored (forward-compatible).
  }
  prefs.end();
  f.close();
  return true;
}

// v1.10: display label for a hold-time preset.
const char *holdLabel(int ms) {
  switch (ms) {
    case 0: return "Tap";
    case 500: return "0.5 s";
    case 1000: return "1 s";
    case 2000: return "2 s";
    case 3000: return "3 s";
    case 5000: return "5 s";
  }
  return "?";
}

// v1.7: derive the mDNS host from the device name -- lowercase, keep
// [a-z0-9-], everything else becomes '-', repeats collapsed, leading and
// trailing '-' trimmed; empty result falls back to "cyd-launcher".
void deriveMdnsHost() {
  int o = 0;
  bool lastDash = true;   // starts true so a leading '-' is never emitted
  for (int i = 0; deviceName[i] && o < (int)sizeof(mdnsHost) - 1; i++) {
    char c = deviceName[i];
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) { mdnsHost[o++] = c; lastDash = false; }
    else if (!lastDash) { mdnsHost[o++] = '-'; lastDash = true; }
  }
  while (o > 0 && mdnsHost[o - 1] == '-') o--;
  mdnsHost[o] = 0;
  if (o == 0) strcpy(mdnsHost, "cyd-launcher");
}

// Human-readable byte count: whole MB under 1024 MB, else GB with 1 decimal.
void humanBytes(uint64_t bytes, char *out, int len) {
  if (bytes < 1024ULL * 1048576ULL)
    snprintf(out, len, "%llu MB", (unsigned long long)(bytes / 1048576ULL));
  else
    snprintf(out, len, "%llu.%llu GB",
             (unsigned long long)(bytes / 1073741824ULL),
             (unsigned long long)((bytes % 1073741824ULL) * 10ULL / 1073741824ULL));
}

void loadSettings() {
  prefs.begin("launcher", true);
  brightnessPct = prefs.getInt("bright", 100);
  // v1.14 (#10): saved UI rotation and (#11) the LED-flash option.
  // Calibration is per-rotation from v1.14 and is loaded by
  // loadCalFor() after this function closes prefs (below).
  uiRotation = prefs.getInt("rot", 0);
  if (uiRotation < 0 || uiRotation > 3) uiRotation = 0;
  ledFlash = prefs.getBool("ledFlash", false);
  lastGoodWifi = prefs.getInt("lastGood", 0);
  // v1.7 additions: sort mode, launch counter, last-launched app, device name.
  sortMode = prefs.getInt("sortMode", 0);
  holdMs = prefs.getInt("holdMs", 3000);
  if (holdMs < 0 || holdMs > 10000) holdMs = 3000;
  launchCounter = (uint32_t)prefs.getInt("lcCtr", 0);
  String la = prefs.getString("lastApp", "");
  strncpy(lastAppFolder, la.c_str(), sizeof(lastAppFolder) - 1);
  lastAppFolder[sizeof(lastAppFolder) - 1] = 0;
  String dn = prefs.getString("devName", "CYD-Launcher");
  if (dn.length() == 0) dn = "CYD-Launcher";
  strncpy(deviceName, dn.c_str(), sizeof(deviceName) - 1);
  deviceName[sizeof(deviceName) - 1] = 0;
  prefs.end();
  loadCalFor(uiRotation);   // v1.14: this rotation's calibration set
  deriveMdnsHost();
}

// v1.14 (#10): calibration is stored PER ROTATION (NVS keys calV0..3 /
// cal00..3). Rotation 0 falls back to the pre-v1.14 single set
// (calV / cal0) so an existing calibration survives the upgrade.
void loadCalFor(int rot) {
  calRot = rot;
  calValid = false;
  char kb[8], kv[8];
  snprintf(kb, sizeof(kb), "cal0%d", rot);
  snprintf(kv, sizeof(kv), "calV%d", rot);
  prefs.begin("launcher", true);
  bool v = prefs.getBool(kv, false);
  const char *useK = kb;
  if (!v && rot == 0) { v = prefs.getBool("calV", false); useK = "cal0"; }
  if (v) {
    float tmp[6];
    if (prefs.getBytes(useK, tmp, sizeof(tmp)) == sizeof(tmp)) {
      memcpy(calCoef, tmp, sizeof(tmp));
      calValid = true;
    }
  }
  prefs.end();
}

void applyRotation() {
  tft.setRotation(uiRotation);
  SCR_W = tft.width();
  SCR_H = tft.height();
}

// v1.14 (#11): RGB LED helpers. Active LOW: HIGH = off.
void ledAllOff() {
  digitalWrite(LED_R_PIN, HIGH);
  digitalWrite(LED_G_PIN, HIGH);
  digitalWrite(LED_B_PIN, HIGH);
  ledOn = false;
}

// Slow blue flash while a web upload runs -- only when the user turned
// the option on. Called from maybeDrawUploadOverlay() (the chunk-
// callback path) and from loop(), so it also stops promptly at the end.
void ledService() {
  if (ledFlash && upActive) {
    if (millis() - ledLastToggle >= 500) {
      ledLastToggle = millis();
      ledOn = !ledOn;
      digitalWrite(LED_B_PIN, ledOn ? LOW : HIGH);
    }
  } else if (ledOn) ledAllOff();
}

// v1.14: bootnext cross-boot. The Music Box sister apps (Music-Box-IR /
// Music-Box-BT) write /CYD-Launcher/bootnext.txt naming a folder, then
// return here via the usual return snippet; if the file names a folder
// that has an app.bin, boot straight into it instead of the menu, so
// the round trip is one tap. The file is always deleted once read, and
// anything missing/empty/unknown falls through to the normal menu.
void checkBootNext() {
  const char *path = "/CYD-Launcher/bootnext.txt";
  if (!SD.exists(path)) return;
  String line;
  File f = SD.open(path, FILE_READ);
  if (f) { line = f.readStringUntil('\n'); f.close(); }
  SD.remove(path);
  line.trim();
  if (!line.length()) return;
  for (int i = 0; i < appCount; i++) {
    if (line == apps[i].folder) { launchApp(i); return; }
  }
}

void applyBacklight() {
  int duty = brightnessPct * 255 / 100;
  ledcWrite(0, duty);
}

// Small FNV-ish hash so per-folder NVS keys stay within the 15-char limit.
uint32_t folderHash(const char *s) {
  uint32_t h = 2166136261u;
  while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
  return h;
}

void nvsKey(char *out, const char *prefix, const char *folder) {
  snprintf(out, 16, "%s%08lx", prefix, (unsigned long)folderHash(folder));
}

bool getFailedFlag(const char *folder) {
  char k[16]; nvsKey(k, "ff", folder);
  prefs.begin("launcher", true);
  bool v = prefs.getBool(k, false);
  prefs.end();
  return v;
}

void setFailedFlag(const char *folder, bool v) {
  char k[16]; nvsKey(k, "ff", folder);
  prefs.begin("launcher", false);
  prefs.putBool(k, v);
  prefs.end();
  exportSettings();   // v1.15 (#17)
}

// v1.7: per-app last-launch counter value, under an "L"-prefixed hash key
// (same scheme as the "ff" failed-flag keys).
uint32_t getLastLaunch(const char *folder) {
  char k[16]; nvsKey(k, "L", folder);
  prefs.begin("launcher", true);
  int v = prefs.getInt(k, 0);
  prefs.end();
  return (uint32_t)v;
}

void setLastLaunch(const char *folder, uint32_t v) {
  char k[16]; nvsKey(k, "L", folder);
  prefs.begin("launcher", false);
  prefs.putInt(k, (int)v);
  prefs.end();
  exportSettings();   // v1.15 (#17)
}

// v1.15 (#20): tiny launch log on SD (/CYD-Launcher/log.txt) -- boots,
// launches, return verdicts and uploads, so an "app bounced" report
// can be read off the card afterwards (web: /log). Capped at ~32 KB;
// when it grows past that it starts over with a rotation note.
// Timestamps are local time once NTP has synced, else t+<seconds>.
void logEvent(const char *fmt, ...) {
  if (!sdOk) return;
  File f = SD.open("/CYD-Launcher/log.txt", FILE_APPEND);
  if (!f) return;
  if (f.size() > 32768) {
    f.close();
    SD.remove("/CYD-Launcher/log.txt");
    f = SD.open("/CYD-Launcher/log.txt", FILE_WRITE);
    if (!f) return;
    f.println("(log rotated)");
  }
  char ts[24];
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", &tmv);
  } else {
    snprintf(ts, sizeof(ts), "t+%lus", (unsigned long)(millis() / 1000));
  }
  char msg[128];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  f.printf("%s %s\n", ts, msg);
  f.close();
}

// ============================================================================
//  TOUCH -- bit-bang XPT2046 (copied pattern from CYD-Helvetictoc v1.4).
//  Software SPI on the touch chip's own pins: no peripheral / pin-mux fight
//  with TFT_eSPI (display) or SD. Median-of-5 raw reads, affine calibration
//  fitted from 4 corner taps. Launcher is FIXED portrait rotation 0, so a
//  single calibration set is stored (NVS keys cal0/calV, same mechanism
//  Helvetictoc uses per-rotation).
// ============================================================================
void touchBegin() { digitalWrite(TOUCH_CS_PIN, LOW); delayMicroseconds(2); }
void touchEnd()   { digitalWrite(TOUCH_CS_PIN, HIGH); }

uint16_t touchReadChannel(uint8_t cmd) {
  for (int i = 7; i >= 0; i--) {
    digitalWrite(TOUCH_MOSI_PIN, (cmd >> i) & 1);
    digitalWrite(TOUCH_CLK_PIN, HIGH); delayMicroseconds(1);
    digitalWrite(TOUCH_CLK_PIN, LOW);  delayMicroseconds(1);
  }
  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    digitalWrite(TOUCH_CLK_PIN, HIGH); delayMicroseconds(1);
    v = (uint16_t)((v << 1) | (digitalRead(TOUCH_MISO_PIN) ? 1 : 0));
    digitalWrite(TOUCH_CLK_PIN, LOW);  delayMicroseconds(1);
  }
  return (v >> 3) & 0x0FFF;
}

int touchPressureZ() {
  touchBegin();
  uint16_t z1 = touchReadChannel(0xB0);
  uint16_t z2 = touchReadChannel(0xC0);
  touchEnd();
  return (int)z1 + 4095 - (int)z2;
}

bool touchRawSample(uint16_t &rx, uint16_t &ry) {
  touchBegin();
  uint16_t z1 = touchReadChannel(0xB0);
  uint16_t z2 = touchReadChannel(0xC0);
  int z = (int)z1 + 4095 - (int)z2;
  if (z < 350) { touchEnd(); return false; }
  rx = touchReadChannel(0xD0);
  ry = touchReadChannel(0x90);
  touchReadChannel(0x90);
  touchEnd();
  return rx > 100 && rx < 4000 && ry > 100 && ry < 4000;
}

bool touchRawMedian(uint16_t &rx, uint16_t &ry) {
  uint16_t xs[5], ys[5]; int got = 0;
  for (int i = 0; i < 12 && got < 5; i++) {
    uint16_t x, y;
    if (touchRawSample(x, y)) { xs[got] = x; ys[got] = y; got++; }
    delay(2);
  }
  if (got < 3) return false;
  for (int i = 0; i < got - 1; i++)
    for (int j = i + 1; j < got; j++) {
      if (xs[j] < xs[i]) { uint16_t t = xs[i]; xs[i] = xs[j]; xs[j] = t; }
      if (ys[j] < ys[i]) { uint16_t t = ys[i]; ys[i] = ys[j]; ys[j] = t; }
    }
  rx = xs[got / 2]; ry = ys[got / 2];
  return true;
}

bool touchPressed() {
  if (digitalRead(TOUCH_IRQ_PIN) == LOW) return true;
  return touchPressureZ() > 350;
}

bool readTouch(int &sx, int &sy) {
  if (!calValid) return false;
  if (!touchPressed()) return false;
  uint16_t rx, ry;
  if (!touchRawMedian(rx, ry)) return false;
  sx = constrain((int)lroundf(calCoef[0] * rx + calCoef[1] * ry + calCoef[2]), 0, SCR_W - 1);
  sy = constrain((int)lroundf(calCoef[3] * rx + calCoef[4] * ry + calCoef[5]), 0, SCR_H - 1);
  return true;
}

bool solveAxis(const float r[3][2], const float s[3], float out[3]) {
  float det = r[0][0] * (r[1][1] - r[2][1]) - r[0][1] * (r[1][0] - r[2][0])
            + (r[1][0] * r[2][1] - r[2][0] * r[1][1]);
  if (fabsf(det) < 1.0f) return false;
  out[0] = (s[0] * (r[1][1] - r[2][1]) - r[0][1] * (s[1] - s[2]) + (s[1] * r[2][1] - s[2] * r[1][1])) / det;
  out[1] = (r[0][0] * (s[1] - s[2]) - s[0] * (r[1][0] - r[2][0]) + (s[2] * r[1][0] - s[1] * r[2][0])) / det;
  out[2] = (r[0][0] * (r[1][1] * s[2] - r[2][1] * s[1]) - r[0][1] * (r[1][0] * s[2] - r[2][0] * s[1])
            + s[0] * (r[1][0] * r[2][1] - r[2][0] * r[1][1])) / det;
  return true;
}

// ============================================================================
//  Text helpers (v1.1): measured centering / fitting / truncation, so no
//  string is ever printed wider than the space it has.
// ============================================================================
// Shorten io in place until it fits maxW px in the given font.
void truncateToWidth(char *io, int maxW, uint8_t font) {
  tft.setTextFont(font);
  int n = strlen(io);
  while (n > 0 && tft.textWidth(io) > maxW) { n--; io[n] = 0; }
}

void printCentered(int y, const char *text, uint8_t font, uint16_t col, uint16_t bg) {
  tft.setTextFont(font);
  tft.setTextColor(col, bg);
  int x = (SCR_W - tft.textWidth(text)) / 2;
  if (x < 0) x = 0;
  tft.setCursor(x, y);
  tft.print(text);
}

// Centered, stepping font 4 -> font 2 until it fits the screen width,
// truncating (font 2) only if it still doesn't fit.
void printCenteredFit(int y, const char *text, uint16_t col, uint16_t bg) {
  char buf[64];
  strncpy(buf, text, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0;
  tft.setTextFont(4);
  if (tft.textWidth(buf) <= SCR_W - 16) { printCentered(y, buf, 4, col, bg); return; }
  tft.setTextFont(2);
  if (tft.textWidth(buf) > SCR_W - 16) truncateToWidth(buf, SCR_W - 16, 2);
  printCentered(y, buf, 2, col, bg);
}

void runCalibration() {
  const int M = 24;
  const int cornerX[4] = {M, SCR_W - M, M, SCR_W - M};
  const int cornerY[4] = {M, M, SCR_H - M, SCR_H - M};
  float rawPts[4][2];
  for (int c = 0; c < 4; c++) {
    tft.fillScreen(COL_BG);
    // Instruction block centered on screen (title y=138, step line y=170);
    // the + markers themselves stay in the corners.
    printCentered(138, "Touch calibration", 4, COL_TEXT, COL_BG);
    char step[48];
    snprintf(step, sizeof(step), "Tap the + marker, corner %d of 4", c + 1);
    printCentered(170, step, 2, COL_DIM, COL_BG);
    int cx = cornerX[c], cy = cornerY[c];
    tft.drawCircle(cx, cy, 10, TFT_MAGENTA);
    tft.drawLine(cx - 14, cy, cx + 14, cy, TFT_MAGENTA);
    tft.drawLine(cx, cy - 14, cx, cy + 14, TFT_MAGENTA);
    while (!touchPressed()) delay(10);
    uint32_t sumX = 0, sumY = 0; int n = 0;
    unsigned long t0 = millis();
    while (touchPressed() && millis() - t0 < 3000) {
      uint16_t x, y;
      if (touchRawSample(x, y)) { sumX += x; sumY += y; n++; }
      delay(5);
    }
    if (n == 0) { c--; delay(400); continue; }
    rawPts[c][0] = (float)sumX / n;
    rawPts[c][1] = (float)sumY / n;
    tft.fillCircle(cx, cy, 6, TFT_GREEN);
    while (touchPressed()) delay(10);
    delay(200);
  }
  float scr[4][2] = {{(float)cornerX[0], (float)cornerY[0]}, {(float)cornerX[1], (float)cornerY[1]},
                     {(float)cornerX[2], (float)cornerY[2]}, {(float)cornerX[3], (float)cornerY[3]}};
  const int triA[3] = {0, 1, 2};
  const int triB[3] = {1, 3, 2};
  float coef[6] = {0, 0, 0, 0, 0, 0};
  bool ok = true;
  for (int half = 0; half < 2 && ok; half++) {
    const int *tri = half ? triB : triA;
    float r[3][2], sxArr[3], syArr[3], ax[3], ay[3];
    for (int i = 0; i < 3; i++) {
      r[i][0] = rawPts[tri[i]][0]; r[i][1] = rawPts[tri[i]][1];
      sxArr[i] = scr[tri[i]][0];   syArr[i] = scr[tri[i]][1];
    }
    ok = solveAxis(r, sxArr, ax) && solveAxis(r, syArr, ay);
    if (ok) for (int i = 0; i < 3; i++) { coef[i] += ax[i] / 2; coef[3 + i] += ay[i] / 2; }
  }
  tft.fillScreen(COL_BG);
  if (ok) {
    memcpy(calCoef, coef, sizeof(coef));
    calValid = true;
    prefs.begin("launcher", false);
    char kb2[8], kv2[8];   // v1.14: save under the ACTIVE rotation's keys
    snprintf(kb2, sizeof(kb2), "cal0%d", calRot);
    snprintf(kv2, sizeof(kv2), "calV%d", calRot);
    prefs.putBytes(kb2, calCoef, sizeof(calCoef));
    prefs.putBool(kv2, true);
    prefs.end();
    printCentered(146, "Calibration saved.", 4, COL_TEXT, COL_BG);
  } else {
    printCentered(146, "Calibration failed.", 4, COL_ERR, COL_BG);
  }
  delay(1200);
  while (touchPressed()) delay(10);
  lastTouchMs = millis();
}

// ============================================================================
//  UI drawing -- text only, no icons. Fixed layout: header 34, 6 rows x 42,
//  footer 36 (Prev / page dots / Next).
// ============================================================================
String clockText() {
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);
  if (tmv.tm_year < 120) return String("");   // NTP not synced yet
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  return String(buf);
}

void drawHeader(const char *title) {
  tft.fillRect(0, 0, SCR_W, HEADER_H, COL_HDR);
  tft.setTextColor(COL_TEXT, COL_HDR);
  if (screenState == SCR_MENU) {
    // v1.6 front page: the title is drawn in SMALL text (font 2, per the
    // user's "reduce the title if necessary") so the per-boot PIN fits in
    // small text at the top beside it. Ladder: "PIN nnnn  <IP>" if it fits
    // beside the title, else just "PIN nnnn" (WiFi state appends only
    // when offline, where there is no IP competing for room).
    // v1.7: the title is now the (variable, up to 24 chars) device name,
    // so it is TRUNCATED in font 2 to whatever room the chosen right side
    // leaves -- a long custom name can no longer run under the PIN/IP.
    tft.setTextFont(2);
    // v1.11: when the web is PIN-locked, the banner says so instead of
    // showing the PIN -- the lock clears only on a power reset.
    String right = pinLocked ? String("PIN LOCKED") : String("PIN ") + sessionPin;
    if (!pinLocked && wifiConnected) {
      String withIp = right + "  " + WiFi.localIP().toString();
      // Keep the IP only if at least ~56 px remain for the title.
      if (tft.textWidth(withIp) + 56 + 18 <= SCR_W) right = withIp;
    } else if (!pinLocked) {
      String withWifi = right + "  WiFi --";
      if (tft.textWidth(withWifi) + 56 + 18 <= SCR_W) right = withWifi;
    }
    int rightW = tft.textWidth(right);
    char tbuf[32];
    strncpy(tbuf, title, sizeof(tbuf) - 1); tbuf[sizeof(tbuf) - 1] = 0;
    truncateToWidth(tbuf, SCR_W - 16 - rightW - 10, 2);
    tft.setTextColor(COL_TEXT, COL_HDR);
    tft.setCursor(8, 9);
    tft.print(tbuf);
    tft.setTextColor(COL_ACCENT, COL_HDR);
    tft.setCursor(SCR_W - 8 - rightW, 9);
    tft.print(right);
    tft.drawLine(0, HEADER_H - 1, SCR_W, HEADER_H - 1, COL_SEP);
    return;
  }
  // All other screens: font-4 title, truncated to the header width.
  char tbuf[40];
  strncpy(tbuf, title, sizeof(tbuf) - 1); tbuf[sizeof(tbuf) - 1] = 0;
  truncateToWidth(tbuf, SCR_W - 16, 4);
  tft.setTextFont(4);
  tft.setCursor(8, 7);
  tft.print(tbuf);
  tft.drawLine(0, HEADER_H - 1, SCR_W, HEADER_H - 1, COL_SEP);
}

void drawFooter(int page, int pages) {
  int y = SCR_H - FOOTER_H;
  tft.fillRect(0, y, SCR_W, FOOTER_H, COL_HDR);
  tft.drawLine(0, y, SCR_W, y, COL_SEP);
  tft.setTextFont(2);
  tft.setTextColor(page > 0 ? COL_TEXT : COL_DIM, COL_HDR);
  tft.setCursor(10, y + 10); tft.print("< Prev");
  tft.setTextColor(page < pages - 1 ? COL_TEXT : COL_DIM, COL_HDR);
  String nx = "Next >";
  tft.setCursor(SCR_W - 10 - tft.textWidth(nx), y + 10); tft.print(nx);
  // page dots (filled = current), drawn as small squares
  int totalW = pages * 12 - 4;
  int x0 = (SCR_W - totalW) / 2;
  for (int i = 0; i < pages; i++)
    tft.fillRect(x0 + i * 12, y + 14, 8, 8, i == page ? COL_ACCENT : COL_SEP);
}

// ---- WiFi footer (v1.2; left zone relabelled "< Top" in v1.7) --------------
// The WiFi list needs Top AND Prev/Next AND page dots in one 36 px band.
// These zone constants are used by BOTH drawWifiFooter() and the WiFi list /
// searching touch handlers, so drawing and hit-testing can never disagree.
//   footer band: y = SCR_H-FOOTER_H .. SCR_H-1   (284..319)
//   Top zone:    x <  WIFI_FT_BACK_W             (0..69),   label at x=8
//   dots:        centered on WIFI_FT_DOTS_CX     (x=110)
//   Prev zone:   x in [WIFI_FT_PREV_X, WIFI_FT_NEXT_X)  (150..194)
//   Next zone:   x >= WIFI_FT_NEXT_X             (195..239)
#define WIFI_FT_BACK_W 70
#define WIFI_FT_DOTS_CX 110
#define WIFI_FT_PREV_X 150
#define WIFI_FT_NEXT_X 195

void drawWifiFooter(int page, int pages) {
  int y = SCR_H - FOOTER_H;
  tft.fillRect(0, y, SCR_W, FOOTER_H, COL_HDR);
  tft.drawLine(0, y, SCR_W, y, COL_SEP);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(8, y + 10); tft.print("< Top");
  // page dots, centered on WIFI_FT_DOTS_CX (not the screen center -- the
  // right side of this footer is wider than the left)
  int totalW = pages * 12 - 4;
  int x0 = WIFI_FT_DOTS_CX - totalW / 2;
  for (int i = 0; i < pages; i++)
    tft.fillRect(x0 + i * 12, y + 14, 8, 8, i == page ? COL_ACCENT : COL_SEP);
  tft.setTextColor(page > 0 ? COL_TEXT : COL_DIM, COL_HDR);
  tft.setCursor(WIFI_FT_PREV_X + 2, y + 10); tft.print("Prev");
  tft.setTextColor(page < pages - 1 ? COL_TEXT : COL_DIM, COL_HDR);
  tft.setCursor(WIFI_FT_NEXT_X + 2, y + 10); tft.print("Next");
}

// Searching screen's footer: same band and same Top zone, nothing else
// active (Prev/Next are not drawn; the hit test ignores them here).
void drawSearchingFooter() {
  int y = SCR_H - FOOTER_H;
  tft.fillRect(0, y, SCR_W, FOOTER_H, COL_HDR);
  tft.drawLine(0, y, SCR_W, y, COL_SEP);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(8, y + 10); tft.print("< Top");
}

void drawTextRow(int slot, const char *main, const char *right) {
  int y = HEADER_H + slot * ROW_H;
  tft.fillRect(0, y, SCR_W, ROW_H, COL_ROW);
  int rightW = 0;
  if (right && right[0]) {
    tft.setTextFont(2);
    rightW = tft.textWidth(String(right));
  }
  // Main label is truncated so it can never run under the right-side text.
  int budget = SCR_W - 20 - (rightW ? rightW + 12 : 0);
  if (budget < 40) budget = 40;
  char mbuf[56];
  strncpy(mbuf, main, sizeof(mbuf) - 1); mbuf[sizeof(mbuf) - 1] = 0;
  truncateToWidth(mbuf, budget, 4);
  tft.setTextColor(COL_TEXT, COL_ROW);
  tft.setTextFont(4);
  tft.setCursor(10, y + 11);
  tft.print(mbuf);
  if (rightW) {
    tft.setTextFont(2);
    tft.setTextColor(COL_DIM, COL_ROW);
    tft.setCursor(SCR_W - 8 - rightW, y + 13);
    tft.print(right);
  }
  tft.drawLine(0, y + ROW_H - 1, SCR_W, y + ROW_H - 1, COL_SEP);
}

// Very small word-wrap printer (font 2, ~30 chars per line at w=224).
// Capped at 9 lines so text can never run into a footer/button drawn below;
// returns the y just past the last printed line.
int drawWrapped(int x, int y, int w, const char *text, uint16_t col) {
  tft.setTextFont(2);
  tft.setTextColor(col, COL_BG);
  int maxChars = w / 8;
  if (maxChars > 40) maxChars = 40;
  char line[64];
  int li = 0, cy = y, lines = 0;
  const char *p = text;
  char word[48];
  while (*p) {
    int wi = 0;
    while (*p && *p != ' ' && wi < 46) word[wi++] = *p++;
    word[wi] = 0;
    if (*p == ' ') p++;
    if (li + wi > maxChars && li > 0) {
      line[li] = 0; tft.setCursor(x, cy); tft.print(line); cy += 18; li = 0;
      if (++lines >= 9) return cy;
    }
    if (li > 0) line[li++] = ' ';
    memcpy(line + li, word, wi); li += wi;
  }
  if (li > 0) { line[li] = 0; tft.setCursor(x, cy); tft.print(line); cy += 18; }
  return cy;
}

void showMessage(const char *title, const char *body, ScreenState back) {
  strncpy(msgTitle, title, sizeof(msgTitle) - 1); msgTitle[sizeof(msgTitle) - 1] = 0;
  strncpy(msgBody, body, sizeof(msgBody) - 1); msgBody[sizeof(msgBody) - 1] = 0;
  msgReturn = back;
  screenState = SCR_MESSAGE;
  needRedraw = true;
}

// Menu rows: apps, then (if none) "No apps yet", then the 2 system rows.
// v1.7: WiFi Setup moved into Options, so only Upload App + Options remain.
int menuRowCount() { return (appCount > 0 ? appCount : 1) + 2; }
int menuPages() { int p = (menuRowCount() + rowsPerPage() - 1) / rowsPerPage(); return p < 1 ? 1 : p; }

void drawMenu() {
  tft.fillScreen(COL_BG);
  drawHeader(deviceName);
  int start = menuPage * rowsPerPage();
  bool statusDrawn = false;   // v1.7 D1: status line in the FIRST empty slot
  for (int s = 0; s < rowsPerPage(); s++) {
    int idx = start + s;
    if (idx >= menuRowCount()) {
      int y = HEADER_H + s * ROW_H;
      tft.fillRect(0, y, SCR_W, ROW_H, COL_BG);
      if (!statusDrawn) {
        statusDrawn = true;
        // Status only -- NOT a tappable row (handleMenuTap ignores
        // idx >= menuRowCount()). Font 2, vertically centered in the band.
        char st[56];
        if (!sdOk) snprintf(st, sizeof(st), "No SD card");
        else {
          char fb[20];
          humanBytes(SD.totalBytes() - SD.usedBytes(), fb, sizeof(fb));
          snprintf(st, sizeof(st), "%d apps - SD free %s", appCount, fb);
        }
        truncateToWidth(st, SCR_W - 20, 2);
        tft.setTextFont(2);
        tft.setTextColor(COL_DIM, COL_BG);
        tft.setCursor(10, y + (ROW_H - 16) / 2);
        tft.print(st);
      }
      continue;
    }
    if (appCount > 0 && idx < appCount) {
      char right[32] = "";
      if (apps[idx].badBin) snprintf(right, sizeof(right), "! bad bin");
      else if (apps[idx].failed) snprintf(right, sizeof(right), "! failed");
      else if (lastAppFolder[0] && strcmp(apps[idx].folder, lastAppFolder) == 0) {
        // v1.7 D3: last-launched marker (failed flag keeps priority).
        if (apps[idx].version[0]) snprintf(right, sizeof(right), "%s last", apps[idx].version);
        else snprintf(right, sizeof(right), "last");
      }
      else if (apps[idx].version[0]) snprintf(right, sizeof(right), "%s", apps[idx].version);
      drawTextRow(s, apps[idx].name, right);
    } else if (appCount == 0 && idx == 0) {
      drawTextRow(s, "No apps yet", "");
    } else {
      int sys = idx - (appCount > 0 ? appCount : 1);
      const char *lbl = sys == 0 ? "+ Upload App" : "Options";
      drawTextRow(s, lbl, "");
    }
  }
  drawFooter(menuPage, menuPages());
}

int wifiRowCount() { return scanCount + 1; }   // + Rescan row
int wifiPages() { int p = (wifiRowCount() + rowsPerPage() - 1) / rowsPerPage(); return p < 1 ? 1 : p; }

bool ssidIsSaved(const char *ssid) {
  for (int i = 0; i < wifiCount; i++) if (strcmp(wifiCreds[i].ssid, ssid) == 0) return true;
  return false;
}

void drawWifiList() {
  tft.fillScreen(COL_BG);
  drawHeader("WiFi Setup");
  int start = wifiListPage * rowsPerPage();
  for (int s = 0; s < rowsPerPage(); s++) {
    int idx = start + s;
    if (idx >= wifiRowCount()) { tft.fillRect(0, HEADER_H + s * ROW_H, SCR_W, ROW_H, COL_BG); continue; }
    if (idx < scanCount) {
      char main[40];
      snprintf(main, sizeof(main), "%s%s", ssidIsSaved(scanSsid[idx]) ? "OK " : "", scanSsid[idx]);
      char right[24];
      const char *str = scanRssi[idx] >= -55 ? "Strong" : (scanRssi[idx] >= -70 ? "Medium" : "Weak");
      snprintf(right, sizeof(right), "%s%s", str, scanEnc[idx] != WIFI_AUTH_OPEN ? " lock" : "");
      drawTextRow(s, main, right);
    } else {
      drawTextRow(s, "Rescan", "");
    }
  }
  drawWifiFooter(wifiListPage, wifiPages());
}

// v1.2 searching screen: shown while the async scan runs (loop() polls
// scanComplete() and redraws this every ~200 ms so the bar animates).
//   header              y 0..33
//   "Searching..."      y 118..143  (font 4, centered)
//   animated bar track  y 158..173
//   hint                y 190..205  (font 2)
//   Top footer          y 284..319  (drawSearchingFooter, Top zone only)
void drawSearching() {
  tft.fillScreen(COL_BG);
  drawHeader("WiFi Setup");
  printCentered(SCR_H * 37 / 100, "Searching for WiFi...", 4, COL_TEXT, COL_BG);
  int trackX = 10, trackW = SCR_W - 20;
  int sTrackY = SCR_H * 49 / 100;
  tft.drawRect(trackX, sTrackY, trackW, 16, COL_SEP);
  int blockW = 56;
  int travel = trackW - blockW - 4;
  int pos = (int)((millis() % 1200UL) * (unsigned long)travel / 1200UL);
  tft.fillRect(trackX + 2 + pos, sTrackY + 2, blockW, 12, COL_ACCENT);
  printCentered(SCR_H * 59 / 100, "Tap Top to cancel", 2, COL_DIM, COL_BG);
  drawSearchingFooter();
}

// ============================================================================
//  WiFi password keyboard (v1.1 rebuild) -- ONE unit grid used by BOTH the
//  drawing code and the touch hit-test, so they can never disagree.
//
//  Page layout math (everything inside 320 px, nothing past y=318):
//    header                  y 0..33      (34)
//    Top chip + "Network:"   y 38..59     (chip x 4..71; SSID from x=80,
//                                          truncated to the remaining width)
//    "Password:" + Show/Hide y 60..75     (font 2 line)
//    password field          y 78..115    (38 tall, rounded)
//    keyboard rows           y 120..271   (4 rows x 38; keys inset 2 px per
//                                          side, giving 4 px visual gaps)
//    Save & Join button      y 276..317   (42 tall)
//  (No room for a Top hint line at the bottom -- Top is the chip in the
//  Network row, plus the header top-left tap as before; both go straight
//  to the front page since v1.7.)
//
//  Unit grid: side margin 4 px, 10 units across the remaining 232 px, so
//  1 unit = 23.2 px. kbUnitX(u) is the pixel x of a unit boundary.
//    row 0: 10 char keys, u = 0..10
//    row 1: 9 char keys centered, u = 0.5..9.5
//    row 2: SHF (1.5u) + 7 char keys (u 1.5..8.5) + DEL (1.5u)
//    row 3: 123/ABC (2u) + space (6u) + Clr (2u)
//  Symbols mode uses the same grid (row 2: 8 chars at u 0.5..8.5 + DEL 1.5u).
// ============================================================================
#define KB_MARGIN 4
#define KB_UNITS 10
// v1.14 (#10): the keyboard's vertical geometry follows the live screen
// height -- portrait keeps the original v1.1 numbers; landscape (240
// tall) uses a compact set that still fits field + 4 rows + Save.
int kbRowH()   { return SCR_H >= 320 ? 38 : 27; }
int kbTop()    { return SCR_H >= 320 ? 120 : 92; }
int kbFieldY() { return SCR_H >= 320 ? 78 : 56; }
int kbFieldH() { return SCR_H >= 320 ? 38 : 28; }
int kbSaveY()  { return SCR_H >= 320 ? 276 : 204; }
int kbSaveH()  { return SCR_H >= 320 ? 42 : 32; }
int kbBackY()  { return SCR_H >= 320 ? 38 : 36; }
int kbBackH()  { return SCR_H >= 320 ? 22 : 18; }
// Password-screen Top chip (v1.2 as Back; v1.7 relabelled "< Top", widened
// 60 -> 68, and retargeted straight to the front page): drawn by
// drawWifiPass, hit-tested by kbHitTest -- one set of constants for both.
#define KB_BACK_X 4
#define KB_BACK_W 68

int kbUnitX(float u) {
  return KB_MARGIN + (int)lroundf(u * (SCR_W - 2 * KB_MARGIN) / (float)KB_UNITS);
}

// Build the key list for one row from the current kbSymbols state.
int kbRowKeys(int row, KbKey *out) {
  int n = 0;
  if (row == 3) {
    out[n++] = {0.0f, 2.0f, 0, KBA_MODE};
    out[n++] = {2.0f, 6.0f, 0, KBA_SPACE};
    out[n++] = {8.0f, 2.0f, 0, KBA_CLEAR};
    return n;
  }
  if (kbSymbols) {
    static const char *rows[3] = {"1234567890", "-/:;()&@\"", ".,?!'#+*"};
    const char *chars = rows[row];
    int cnt = strlen(chars);
    float start = (row == 0) ? 0.0f : 0.5f;
    for (int i = 0; i < cnt; i++) out[n++] = {start + (float)i, 1.0f, chars[i], KBA_CHAR};
    if (row == 2) out[n++] = {8.5f, 1.5f, 0, KBA_BACK};
    return n;
  }
  static const char *rows[3] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
  const char *chars = rows[row];
  int cnt = strlen(chars);
  if (row == 2) {
    out[n++] = {0.0f, 1.5f, 0, KBA_SHIFT};
    for (int i = 0; i < cnt; i++) out[n++] = {1.5f + (float)i, 1.0f, chars[i], KBA_CHAR};
    out[n++] = {8.5f, 1.5f, 0, KBA_BACK};
  } else {
    float start = (row == 1) ? 0.5f : 0.0f;
    for (int i = 0; i < cnt; i++) out[n++] = {start + (float)i, 1.0f, chars[i], KBA_CHAR};
  }
  return n;
}

void drawKbRow(int row) {
  KbKey keys[12];
  int n = kbRowKeys(row, keys);
  int y = kbTop() + row * kbRowH();
  for (int i = 0; i < n; i++) {
    int x = kbUnitX(keys[i].u) + 2;
    int w = kbUnitX(keys[i].u + keys[i].span) - kbUnitX(keys[i].u) - 4;
    uint16_t bgc = COL_KEY;
    uint16_t tcol = COL_TEXT;
    uint8_t lfont = 4;
    char label[8] = "";
    switch (keys[i].action) {
      case KBA_CHAR: {
        char c = keys[i].ch;
        if (!kbSymbols && kbShift && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        label[0] = c; label[1] = 0;
        break;
      }
      case KBA_SHIFT: bgc = kbShift ? COL_ACCENT : COL_HDR; strcpy(label, "SHF"); lfont = 2; break;
      case KBA_BACK:  bgc = COL_HDR; strcpy(label, "DEL"); lfont = 2; break;
      case KBA_MODE:  bgc = COL_HDR; strcpy(label, kbSymbols ? "ABC" : "123"); lfont = 2; break;
      case KBA_SPACE: strcpy(label, "space"); lfont = 2; tcol = COL_DIM; break;
      case KBA_CLEAR: bgc = COL_HDR; strcpy(label, "Clr"); lfont = 2; break;
    }
    tft.fillRoundRect(x, y + 2, w, kbRowH() - 4, 5, bgc);
    // Label centered in the key by measured width/height.
    tft.setTextFont(lfont);
    tft.setTextColor(tcol, bgc);
    int th = (lfont == 4) ? 26 : 16;
    tft.setCursor(x + (w - tft.textWidth(label)) / 2, y + 2 + (kbRowH() - 4 - th) / 2);
    tft.print(label);
  }
}

void drawWifiPass() {
  tft.fillScreen(COL_BG);
  drawHeader(kbForName ? "Device Name" : "WiFi Password");   // v1.15 (#21)
  // Network line: a "< Top" chip at the left (v1.7 -- goes straight to
  // the front page, abandoning the password entry; its touch zone is
  // x<76, y 36..62 in kbHitTest, matching KB_BACK_*), then the SSID text
  // starting at x=80, truncated to the remaining width.
  tft.fillRoundRect(KB_BACK_X, kbBackY(), KB_BACK_W, kbBackH(), 4, COL_HDR);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(KB_BACK_X + 6, kbBackY() + 3); tft.print("< Top");
  char net[48];
  if (kbForName) snprintf(net, sizeof(net), "Rename this CYD");   // v1.15 (#21)
  else snprintf(net, sizeof(net), "Network: %s", passSsid);
  truncateToWidth(net, SCR_H >= 320 ? SCR_W - 80 - 8 : SCR_W - 80 - 56, 2);
  tft.setTextColor(COL_DIM, COL_BG);
  tft.setCursor(80, SCR_H >= 320 ? 42 : 39); tft.print(net);
  // "Password:" label with Show/Hide right-aligned on the SAME line,
  // above the field -- never floating over the SSID. (Skipped for the
  // device-name entry: the name is never masked.)
  if (!kbForName) {
    if (SCR_H >= 320) { tft.setCursor(10, 62); tft.print("Password:"); }
    tft.setTextColor(COL_ACCENT, COL_BG);
    const char *sh = passShow ? "Hide" : "Show";
    tft.setCursor(SCR_W - 10 - tft.textWidth(sh), SCR_H >= 320 ? 62 : 39); tft.print(sh);
  }
  // Field (rounded). Display text is clipped to the LAST characters that
  // fit the inner width (~200 px at font 4), plain and masked alike.
  tft.fillRoundRect(8, kbFieldY(), SCR_W - 16, kbFieldH(), 6, COL_FIELD);
  tft.drawRoundRect(8, kbFieldY(), SCR_W - 16, kbFieldH(), 6, COL_SEP);
  char disp[65];
  int n = strlen(passBuf);
  if (passShow || kbForName) { strncpy(disp, passBuf, sizeof(disp) - 1); disp[sizeof(disp) - 1] = 0; }
  else { for (int i = 0; i < n; i++) disp[i] = '*'; disp[n] = 0; }
  tft.setTextFont(4);
  int start = 0;
  while (disp[start] && tft.textWidth(disp + start) > SCR_W - 40) start++;
  tft.setTextColor(COL_TEXT, COL_FIELD);
  tft.setCursor(14, kbFieldY() + (kbFieldH() - 26) / 2);
  tft.print(disp + start);
  for (int r = 0; r < 4; r++) drawKbRow(r);
  // Save & Join (layout math above: y 276..317).
  tft.fillRoundRect(8, kbSaveY(), SCR_W - 16, kbSaveH(), 6, COL_OK);
  printCentered(kbSaveY() + (kbSaveH() - 26) / 2, kbForName ? "Save" : "Save & Join", 4, COL_TEXT, COL_OK);
}

// Minimal QR encoder: byte mode, error level M, versions 1-6.
// Adapted from the algorithm of Nayuki's QR Code generator library
// (MIT). Produces the module matrix for qrDraw() in the sketch.
#define QR_MAX_SIZE 41   // version 6
static bool qrModules[QR_MAX_SIZE][QR_MAX_SIZE];
static bool qrIsFunc[QR_MAX_SIZE][QR_MAX_SIZE];
static int  qrSize = 0;
static int  qrMaskUsed = -1;

static const uint8_t QR_TOTAL_CW[6]  = { 26, 44, 70, 100, 134, 172 };
static const uint8_t QR_ECC_PER[6]   = { 10, 16, 26, 18, 24, 16 };   // level M
static const uint8_t QR_BLOCKS[6]    = { 1, 1, 1, 2, 2, 4 };         // level M
static const uint8_t QR_ALIGN[6]     = { 0, 18, 22, 26, 30, 34 };    // 2nd alignment centre (1st is 6)
static const uint8_t QR_REMAINDER[6] = { 0, 7, 7, 7, 7, 7 };

static uint8_t qrRsMultiply(uint8_t x, uint8_t y) {
  int z = 0;
  for (int i = 7; i >= 0; i--) {
    z = (z << 1) ^ ((z >> 7) * 0x11D);
    if (((y >> i) & 1) != 0) z ^= x;
  }
  return (uint8_t)z;
}

static void qrRsDivisor(int degree, uint8_t *result) {
  memset(result, 0, degree);
  result[degree - 1] = 1;
  int root = 1;
  for (int i = 0; i < degree; i++) {
    for (int j = 0; j < degree; j++) {
      result[j] = qrRsMultiply(result[j], (uint8_t)root);
      if (j + 1 < degree) result[j] ^= result[j + 1];
    }
    root = qrRsMultiply((uint8_t)root, 0x02);
  }
}

static void qrRsRemainder(const uint8_t *data, int dataLen,
                          const uint8_t *gen, int degree, uint8_t *result) {
  memset(result, 0, degree);
  for (int i = 0; i < dataLen; i++) {
    uint8_t factor = data[i] ^ result[0];
    memmove(result, result + 1, degree - 1);
    result[degree - 1] = 0;
    for (int j = 0; j < degree; j++)
      result[j] ^= qrRsMultiply(gen[j], factor);
  }
}

static void qrSetFunc(int x, int y, bool dark) {
  qrModules[y][x] = dark;
  qrIsFunc[y][x] = true;
}

static void qrDrawFindersAndTiming() {
  for (int i = 0; i < qrSize; i++) {
    qrSetFunc(6, i, i % 2 == 0);
    qrSetFunc(i, 6, i % 2 == 0);
  }
  const int pos[3][2] = { {3, 3}, {qrSize - 4, 3}, {3, qrSize - 4} };
  for (int p = 0; p < 3; p++) {
    for (int dy = -4; dy <= 4; dy++)
      for (int dx = -4; dx <= 4; dx++) {
        int x = pos[p][0] + dx, y = pos[p][1] + dy;
        if (x < 0 || x >= qrSize || y < 0 || y >= qrSize) continue;
        int d = dx; if (dy > d) d = dy; if (-dx > d) d = -dx; if (-dy > d) d = -dy;   // Chebyshev distance
        qrSetFunc(x, y, d != 2 && d != 4);
      }
  }
}

static void qrDrawAlignment(int version) {
  if (version == 1) return;
  int a = QR_ALIGN[version - 1];
  const int ctr[2] = { 6, a };
  for (int i = 0; i < 2; i++)
    for (int j = 0; j < 2; j++) {
      int cx = ctr[i], cy = ctr[j];
      // Skip centres in the three finder corners (for versions 2-6
      // this leaves exactly one alignment pattern, at (a, a)).
      bool nearFinder = (cx < 9 && cy < 9) || (cx > qrSize - 10 && cy < 9) ||
                        (cx < 9 && cy > qrSize - 10);
      if (nearFinder) continue;
      for (int dy = -2; dy <= 2; dy++)
        for (int dx = -2; dx <= 2; dx++) {
          int d = dx; if (dy > d) d = dy; if (-dx > d) d = -dx; if (-dy > d) d = -dy;
          qrSetFunc(cx + dx, cy + dy, d != 1);
        }
    }
}

static bool qrGetBit(int x, int i) { return ((x >> i) & 1) != 0; }

static void qrDrawFormat(int mask) {
  int data = mask;   // level M indicator bits are 00
  int rem = data;
  for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
  int bits = ((data << 10) | rem) ^ 0x5412;
  for (int i = 0; i <= 5; i++) qrSetFunc(8, i, qrGetBit(bits, i));
  qrSetFunc(8, 7, qrGetBit(bits, 6));
  qrSetFunc(8, 8, qrGetBit(bits, 7));
  qrSetFunc(7, 8, qrGetBit(bits, 8));
  for (int i = 9; i < 15; i++) qrSetFunc(14 - i, 8, qrGetBit(bits, i));
  for (int i = 0; i < 8; i++) qrSetFunc(qrSize - 1 - i, 8, qrGetBit(bits, i));
  for (int i = 8; i < 15; i++) qrSetFunc(8, qrSize - 15 + i, qrGetBit(bits, i));
  qrSetFunc(8, qrSize - 8, true);   // dark module
}

static void qrApplyMask(int mask) {
  for (int y = 0; y < qrSize; y++)
    for (int x = 0; x < qrSize; x++) {
      if (qrIsFunc[y][x]) continue;
      bool invert;
      switch (mask) {
        case 0: invert = (x + y) % 2 == 0; break;
        case 1: invert = y % 2 == 0; break;
        case 2: invert = x % 3 == 0; break;
        case 3: invert = (x + y) % 3 == 0; break;
        case 4: invert = (x / 3 + y / 2) % 2 == 0; break;
        case 5: invert = (x * y) % 2 + (x * y) % 3 == 0; break;
        case 6: invert = ((x * y) % 2 + (x * y) % 3) % 2 == 0; break;
        default: invert = ((x + y) % 2 + (x * y) % 3) % 2 == 0; break;
      }
      if (invert) qrModules[y][x] = !qrModules[y][x];
    }
}

static int qrPenalty() {
  long result = 0;
  // Rule 1: runs of >= 5 same-colour modules in rows and columns.
  for (int y = 0; y < qrSize; y++) {
    bool col = qrModules[y][0]; int len = 1;
    for (int x = 1; x < qrSize; x++) {
      if (qrModules[y][x] == col) len++;
      else { if (len >= 5) result += len - 2; col = qrModules[y][x]; len = 1; }
    }
    if (len >= 5) result += len - 2;
  }
  for (int x = 0; x < qrSize; x++) {
    bool col = qrModules[0][x]; int len = 1;
    for (int y = 1; y < qrSize; y++) {
      if (qrModules[y][x] == col) len++;
      else { if (len >= 5) result += len - 2; col = qrModules[y][x]; len = 1; }
    }
    if (len >= 5) result += len - 2;
  }
  // Rule 2: 2x2 blocks of one colour.
  for (int y = 0; y + 1 < qrSize; y++)
    for (int x = 0; x + 1 < qrSize; x++)
      if (qrModules[y][x] == qrModules[y][x + 1] &&
          qrModules[y][x] == qrModules[y + 1][x] &&
          qrModules[y][x] == qrModules[y + 1][x + 1]) result += 3;
  // Rule 3: finder-like patterns with a 4-module light zone on one side.
  // Scans run-lengths per line; pattern dark-light-3dark-light-dark
  // (ratio 1:1:3:1:1) with >= 4 light modules before or after.
  for (int dir = 0; dir < 2; dir++) {
    for (int i = 0; i < qrSize; i++) {
      int runs[64]; int nr = 0;
      bool col = dir == 0 ? qrModules[i][0] : qrModules[0][i];
      int len = 1;
      for (int j = 1; j < qrSize; j++) {
        bool c = dir == 0 ? qrModules[i][j] : qrModules[j][i];
        if (c == col) len++;
        else { runs[nr++] = len; col = c; len = 1; }
      }
      runs[nr++] = len;
      bool firstDark = dir == 0 ? qrModules[i][0] : qrModules[0][i];
      for (int r = 0; r + 4 < nr; r++) {
        // runs r..r+4 must be D L D L D (or start light if firstDark false)
        bool startsDark = (r % 2 == 0) == firstDark;
        if (!startsDark) continue;
        if (runs[r + 1] == runs[r] && runs[r + 2] == runs[r] * 3 &&
            runs[r + 3] == runs[r] && runs[r + 4] == runs[r]) {
          bool before = r >= 1 && runs[r - 1] >= runs[r] * 4;
          bool after = r + 5 < nr && runs[r + 5] >= runs[r] * 4;
          if (before || after) result += 40;
        }
      }
    }
  }
  // Rule 4: proportion of dark modules.
  int dark = 0;
  for (int y = 0; y < qrSize; y++)
    for (int x = 0; x < qrSize; x++) if (qrModules[y][x]) dark++;
  int total = qrSize * qrSize;
  int k = (abs(dark * 20 - total * 10) + total - 1) / total - 1;
  if (k < 0) k = 0;
  result += k * 10;
  return (int)result;
}

// Encodes text (byte mode, level M, smallest fitting version 1-6).
// On success qrModules/qrSize hold the matrix; returns false when the
// text is too long even for version 6 (106 bytes).
bool qrEncode(const char *text) {
  int len = (int)strlen(text);
  int version = -1, dataCw = 0;
  for (int v = 1; v <= 6; v++) {
    int dcw = QR_TOTAL_CW[v - 1] - QR_ECC_PER[v - 1] * QR_BLOCKS[v - 1];
    if (len <= dcw - 2) { version = v; dataCw = dcw; break; }
  }
  if (version < 0) return false;
  // Assemble the data bitstream.
  uint8_t data[172]; int bitLen = 0;
  memset(data, 0, sizeof(data));
  auto appendBits = [&](uint32_t val, int n) {
    for (int i = n - 1; i >= 0; i--) {
      int b = bitLen++;
      if ((val >> i) & 1) data[b >> 3] |= (uint8_t)(0x80 >> (b & 7));
    }
  };
  appendBits(0x4, 4);            // byte mode
  appendBits((uint32_t)len, 8);  // character count (versions 1-9)
  for (int i = 0; i < len; i++) appendBits((uint8_t)text[i], 8);
  int capBits = dataCw * 8;
  int term = capBits - bitLen; if (term > 4) term = 4;
  appendBits(0, term);
  while (bitLen % 8 != 0) appendBits(0, 1);
  for (uint8_t pad = 0xEC; bitLen < capBits; pad ^= 0xEC ^ 0x11) appendBits(pad, 8);
  // Error correction + interleaving.
  int eccPer = QR_ECC_PER[version - 1], blocks = QR_BLOCKS[version - 1];
  int perBlock = dataCw / blocks;
  uint8_t gen[26];
  qrRsDivisor(eccPer, gen);
  uint8_t finalCw[172]; int fk = 0;
  uint8_t blockEcc[4][26];
  for (int b = 0; b < blocks; b++)
    qrRsRemainder(data + b * perBlock, perBlock, gen, eccPer, blockEcc[b]);
  for (int i = 0; i < perBlock; i++)
    for (int b = 0; b < blocks; b++) finalCw[fk++] = data[b * perBlock + i];
  for (int i = 0; i < eccPer; i++)
    for (int b = 0; b < blocks; b++) finalCw[fk++] = blockEcc[b][i];
  int totalBits = fk * 8 + QR_REMAINDER[version - 1];
  // Draw function modules, then place the data with each mask and
  // keep the lowest-penalty result.
  qrSize = version * 4 + 17;
  static bool best[QR_MAX_SIZE][QR_MAX_SIZE];
  long bestScore = -1;
  for (int mask = 0; mask < 8; mask++) {
    memset(qrModules, 0, sizeof(qrModules));
    memset(qrIsFunc, 0, sizeof(qrIsFunc));
    qrDrawFindersAndTiming();
    qrDrawAlignment(version);
    qrDrawFormat(mask);   // reserves the format areas (values set per mask)
    // Place data bits (zigzag from bottom right, skipping column 6).
    int bitIdx = 0;
    for (int right = qrSize - 1; right >= 1; right -= 2) {
      if (right == 6) right = 5;
      for (int vert = 0; vert < qrSize; vert++) {
        for (int j = 0; j < 2; j++) {
          int x = right - j;
          bool upward = ((right + 1) & 2) == 0;
          int y = upward ? qrSize - 1 - vert : vert;
          if (!qrIsFunc[y][x]) {
            bool bit = false;
            if (bitIdx < totalBits && bitIdx < fk * 8)
              bit = (finalCw[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1;
            qrModules[y][x] = bit;
            bitIdx++;
          }
        }
      }
    }
    qrApplyMask(mask);
    long score = qrPenalty();
    if (bestScore < 0 || score < bestScore) {
      bestScore = score;
      qrMaskUsed = mask;
      memcpy(best, qrModules, sizeof(best));
    }
  }
  memcpy(qrModules, best, sizeof(qrModules));
  return true;
}

// v1.15 (#18): draw the QR for the CURRENT web address into a box,
// centred, with its 4-module quiet zone. (Replaces the static matrix,
// which kept pointing at the default host after a rename.)
void drawQrBox(int bx, int by, int box) {
  char url[64];
  snprintf(url, sizeof(url), "http://%s.local", mdnsHost);
  if (!qrEncode(url)) return;
  int scale = box / (qrSize + 8);
  if (scale < 1) scale = 1;
  int total = (qrSize + 8) * scale;
  int ox = bx + (box - total) / 2, oy = by + (box - total) / 2;
  tft.fillRect(ox, oy, total, total, TFT_WHITE);
  for (int y = 0; y < qrSize; y++)
    for (int x = 0; x < qrSize; x++)
      if (qrModules[y][x])
        tft.fillRect(ox + (x + 4) * scale, oy + (y + 4) * scale, scale, scale, TFT_BLACK);
}

void drawUploadInfo() {
  // Layout REVERTED to v1.4 in v1.6 (the v1.5 PIN-in-banner version of
  // this page was not wanted; the PIN now ALSO appears in small text on
  // the front page, but this page is back to the stacked original):
  //   header            y 0..33
  //   URL (fitted)      y 36..61    (font 4, steps down if needed)
  //   IP line           y 68..83    (font 2)
  //   PIN label         y 90..105   (font 2)
  //   PIN (font 7)      y 110..157
  //   QR 99x99 centered y 164..262
  //   status line       y 267..282  (waiting / uploads count, one line)
  //   Top footer        y 284..319
  // v1.7: the URL line prints the CURRENT mDNS host (device may have been
  // renamed). v1.15 (#18): the QR is generated from that same host at
  // draw time, so it follows renames too.
  tft.fillScreen(COL_BG);
  drawHeader("Upload App");
  char url[32];
  snprintf(url, sizeof(url), "%s.local", mdnsHost);
  if (SCR_H < 320) {
    // v1.14 (#10): landscape -- text stacked on the left, QR on the
    // right; the portrait stack (PIN + 99px QR + status) cannot fit
    // 240 px of height.
    char ip2[40];
    snprintf(ip2, sizeof(ip2), "IP: %s", WiFi.localIP().toString().c_str());
    tft.setTextFont(2); tft.setTextColor(COL_DIM, COL_BG);
    tft.setCursor(10, 44); tft.print("Web page:");
    char u2[32]; strncpy(u2, url, sizeof(u2) - 1); u2[sizeof(u2) - 1] = 0;
    truncateToWidth(u2, 196, 4);
    tft.setTextFont(4); tft.setTextColor(COL_TEXT, COL_BG);
    tft.setCursor(10, 62); tft.print(u2);
    tft.setTextFont(2); tft.setTextColor(COL_DIM, COL_BG);
    tft.setCursor(10, 102); tft.print(ip2);
    tft.setCursor(10, 124); tft.print("PIN (enter on web page):");
    tft.setTextFont(7); tft.setTextColor(COL_ACCENT, COL_BG);
    tft.setCursor(10, 132); tft.print(sessionPin);
    char st2[44];
    if (sessionUploads > 0) snprintf(st2, sizeof(st2), "Uploads this session: %d", sessionUploads);
    else snprintf(st2, sizeof(st2), "Waiting for uploads...");
    tft.setTextFont(2); tft.setTextColor(COL_DIM, COL_BG);
    tft.setCursor(10, 186); tft.print(st2);
    drawQrBox(SCR_W - 109, 88, 99);   // v1.15 (#18)
    tft.fillRect(0, SCR_H - FOOTER_H, SCR_W, FOOTER_H, COL_HDR);
    tft.setTextFont(2);
    tft.setTextColor(COL_TEXT, COL_HDR);
    tft.setCursor(10, SCR_H - FOOTER_H + 10); tft.print("< Top");
    return;
  }
  printCenteredFit(36, url, COL_TEXT, COL_BG);
  char ip[40];
  snprintf(ip, sizeof(ip), "IP: %s", WiFi.localIP().toString().c_str());
  printCentered(68, ip, 2, COL_DIM, COL_BG);
  printCentered(90, "PIN (enter on web page):", 2, COL_DIM, COL_BG);
  printCentered(110, sessionPin, 7, COL_ACCENT, COL_BG);
  // QR (v1.15 #18): generated for the current host, centred in a
  // 99x99 box at y 164..262.
  drawQrBox((SCR_W - 99) / 2, 164, 99);
  char st[44];
  if (sessionUploads > 0) snprintf(st, sizeof(st), "Uploads this session: %d", sessionUploads);
  else snprintf(st, sizeof(st), "Waiting for uploads...");
  printCentered(267, st, 2, COL_DIM, COL_BG);
  tft.fillRect(0, SCR_H - FOOTER_H, SCR_W, FOOTER_H, COL_HDR);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(10, SCR_H - FOOTER_H + 10); tft.print("< Top");
}

// Uploading overlay. v1.5: drawn from maybeDrawUploadOverlay(), which is
// called from INSIDE the upload chunk callbacks as well as from loop().
// (v1.1 drew it only from loop(), but an upload runs entirely inside
// server.handleClient(), so loop() never got a turn during a transfer
// and the overlay never appeared.)
// v1.13 (#8): when the form sent the file size ahead of the file
// (upTotalBytes > 0), the bar is DETERMINATE -- it fills with the
// transfer and the band reads "n / total KB  pct%". Without a size the
// original indeterminate sliding block + "KB received" remains.
void drawUploading() {
  // v1.11 DIFFERENTIAL redraw (same fix as the Launching screen in
  // v1.9): this used to fillScreen on every call -- several times a
  // second for the whole transfer -- which flashed badly. The statics
  // now paint ONCE per upload (upOverlayReset, set at upload start);
  // after that only the KB band repaints when the number changes, and
  // the bar area erases/redraws only itself.
  static unsigned long lastKb = 0xFFFFFFFFUL;
  static int lastPos = -1;
  static int lastPct = -2;
  static int lastBarW = -1;
  int trackX = 10, trackW = SCR_W - 20;
  int blockW = 56;
  int travel = trackW - blockW - 4;
  if (upAborted) return;   // v1.14 (#13): the Aborted screen owns the display
  int trackY = SCR_H * 57 / 100;   // v1.14: Ys scale with the live height
  if (upOverlayReset) {
    upOverlayReset = false;
    tft.fillScreen(COL_BG);
    printCentered(SCR_H * 26 / 100, "Uploading", 4, COL_TEXT, COL_BG);
    printCenteredFit(SCR_H * 36 / 100, upOverlayName, COL_TEXT, COL_BG);
    tft.drawRect(trackX, trackY, trackW, 16, COL_SEP);
    printCentered(SCR_H * 68 / 100, "Do not power off.", 2, COL_DIM, COL_BG);
    // v1.14 (#13): Abort button -- polled by pollAbortTouch() from
    // maybeDrawUploadOverlay() while the transfer runs.
    int ay = SCR_H * 76 / 100;
    tft.fillRoundRect(50, ay, SCR_W - 100, 40, 6, COL_ERR);
    printCentered(ay + 7, "Abort", 4, COL_TEXT, COL_ERR);
    lastKb = 0xFFFFFFFFUL;
    lastPos = -1;
    lastPct = -2;
    lastBarW = -1;
  }
  unsigned long kb = upBytes / 1024;
  int pct = upTotalBytes ? (int)((uint64_t)upBytes * 100 / upTotalBytes) : -1;
  if (kb != lastKb || pct != lastPct) {
    lastKb = kb;
    lastPct = pct;
    tft.fillRect(0, SCR_H * 47 / 100, SCR_W, 16, COL_BG);   // clear only the KB band
    char kbs[40];
    if (pct >= 0) snprintf(kbs, sizeof(kbs), "%lu / %lu KB  %d%%", kb, (unsigned long)(upTotalBytes / 1024), pct);
    else snprintf(kbs, sizeof(kbs), "%lu KB received", kb);
    printCentered(SCR_H * 47 / 100, kbs, 2, COL_DIM, COL_BG);
  }
  if (pct >= 0) {   // determinate fill, repainted only as it grows
    int bw = (int)((trackW - 4) * pct / 100);
    if (bw != lastBarW) {
      if (bw > lastBarW) tft.fillRect(trackX + 2 + (lastBarW < 0 ? 0 : lastBarW), trackY + 2, bw - (lastBarW < 0 ? 0 : lastBarW), 12, COL_ACCENT);
      lastBarW = bw;
    }
    return;
  }
  int pos = (int)((millis() % 1200UL) * (unsigned long)travel / 1200UL);
  if (pos != lastPos) {
    if (lastPos >= 0) tft.fillRect(trackX + 2 + lastPos, trackY + 2, blockW, 12, COL_BG);
    tft.fillRect(trackX + 2 + pos, trackY + 2, blockW, 12, COL_ACCENT);
    lastPos = pos;
  }
}

// Throttled overlay refresh, safe to call from upload chunk callbacks
// (they run on the loop() task inside server.handleClient()). First call
// after an upload starts draws immediately (upOverlayMs reset at start).
// v1.14 (#13): while an upload runs, touches are otherwise unread (the
// transfer blocks loop() inside server.handleClient()) -- so the Abort
// button is polled here, from the chunk-callback path. A tap inside the
// button discards the rest of the transfer and drops the staging file;
// the browser keeps sending until the file finishes, and the POST
// handler then answers "aborted" instead of finalizing.
void pollAbortTouch() {
  int sx, sy;
  if (!touchPressed() || !readTouch(sx, sy)) return;
  int ay = SCR_H * 76 / 100;
  if (sy >= ay && sy < ay + 40 && sx >= 50 && sx < SCR_W - 50) {
    upAborted = true;
    if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
    tft.fillScreen(COL_BG);
    printCentered(SCR_H * 37 / 100, "Aborted", 4, COL_ERR, COL_BG);
    printCentered(SCR_H * 50 / 100, "Upload cancelled on the CYD.", 2, COL_DIM, COL_BG);
    printCentered(SCR_H * 58 / 100, "The browser may keep sending", 2, COL_DIM, COL_BG);
    printCentered(SCR_H * 65 / 100, "until the file finishes.", 2, COL_DIM, COL_BG);
  }
}

void maybeDrawUploadOverlay() {
  ledService();   // v1.14 (#11): flash/stop the LED with the transfer
  if (!upActive) return;
  if (upOverlayMs != 0 && millis() - upOverlayMs < 250) return;
  upOverlayMs = millis();
  if (!upAborted) pollAbortTouch();
  drawUploading();
}

// Options screen (internal name drawSystem/handleSystemTap kept).
// v1.7: PAGED -- 8 rows over 2 pages, same Prev/Next + dots footer as the
// menu (drawFooter + footerPrevAt/footerNextAt are generic).
//   Page 1: [0] Brightness (value)  [1] WiFi Setup  [2] Calibrate Touch
//           [3] Rescan SD           [4] Sort (value Name/Recent)
//           [5] Device Name (value = current name)
//   Page 2: [0] "CYD-Launcher v" FW_VERSION (inert) [1] "< Top"
int optionsRowCount() { return 12; }   // v1.14: + LED flash, + Rotation; v1.15 (#16): + Wi-Fi Repair
int optionsPages() { int p = (optionsRowCount() + rowsPerPage() - 1) / rowsPerPage(); return p < 1 ? 1 : p; }

void drawSystem() {
  tft.fillScreen(COL_BG);
  drawHeader("Options");
  int start = optionsPage * rowsPerPage();
  for (int s = 0; s < rowsPerPage(); s++) {
    int idx = start + s;
    if (idx >= optionsRowCount()) { tft.fillRect(0, HEADER_H + s * ROW_H, SCR_W, ROW_H, COL_BG); continue; }
    switch (idx) {
      case 0: {
        char b[24]; snprintf(b, sizeof(b), "%d%%", brightnessPct);
        drawTextRow(s, "Brightness", b);
        break;
      }
      case 1: drawTextRow(s, "WiFi Setup", ""); break;
      case 2: drawTextRow(s, "Calibrate Touch", ""); break;
      case 3: drawTextRow(s, "Rescan SD", ""); break;
      case 4: drawTextRow(s, "Sort", sortMode == 1 ? "Recent" : "Name"); break;
      case 5: drawTextRow(s, "Hold to launch", holdLabel(holdMs)); break;
      case 6: drawTextRow(s, "LED flash on upload", ledFlash ? "On" : "Off"); break;
      case 7: {
        char rb[10]; snprintf(rb, sizeof(rb), "%d deg", uiRotation * 90);
        drawTextRow(s, "Rotation", rb);
        break;
      }
      case 8: {
        // Right value is pre-truncated so a long device name leaves the
        // main label a usable budget (drawTextRow truncates it further
        // if needed -- the two can never overlap).
        char dv[25];
        strncpy(dv, deviceName, sizeof(dv) - 1); dv[sizeof(dv) - 1] = 0;
        truncateToWidth(dv, 96, 2);
        drawTextRow(s, "Device Name", dv);
        break;
      }
      case 9: drawTextRow(s, "Wi-Fi Repair", ""); break;
      case 10: drawTextRow(s, "CYD-Launcher v" FW_VERSION, ""); break;
      case 11: drawTextRow(s, "< Top", ""); break;
    }
  }
  drawFooter(optionsPage, optionsPages());
}

// v1.15 (#16): Wi-Fi Repair confirm screen + the repair itself. The
// fault this cures: stale/corrupt Wi-Fi data in NVS makes softAP (and
// sometimes STA) refuse to start in EVERY app (CYD-Chat, CYD-QR-Wallet
// v1.2); the old cure was Erase All Flash, which also removes the
// Launcher. Erasing ONLY the NVS partition fixes it in place: app
// partitions and all SD data survive. Button geometry is computed
// identically in the draw and the tap handler.
int repairBtnY() { return SCR_H * 55 / 100; }

void drawRepairConfirm() {
  tft.fillScreen(COL_BG);
  drawHeader("Wi-Fi Repair");
  drawWrapped(10, HEADER_H + 12, SCR_W - 20,
    "Erase the NVS partition and restart? This is the cure when Wi-Fi or the hotspot will not start in any app (stale Wi-Fi data).",
    COL_TEXT);
  drawWrapped(10, HEADER_H + 88, SCR_W - 20,
    "Apps and SD data are NOT touched, but every app's saved settings reset: Wi-Fi networks, calibrations and options (the Launcher's too).",
    COL_WARN);
  int y = repairBtnY();
  tft.fillRoundRect(8, y, SCR_W - 16, 44, 6, COL_ERR);
  printCentered(y + (44 - 26) / 2, "Erase NVS & restart", 4, COL_TEXT, COL_ERR);
  tft.fillRoundRect(8, y + 56, SCR_W - 16, 44, 6, COL_HDR);
  tft.drawRoundRect(8, y + 56, SCR_W - 16, 44, 6, COL_SEP);
  printCentered(y + 56 + (44 - 26) / 2, "Cancel", 4, COL_TEXT, COL_HDR);
}

void doWifiRepair() {
  tft.fillScreen(COL_BG);
  drawHeader("Wi-Fi Repair");
  printCentered(SCR_H * 40 / 100, "Erasing NVS...", 2, COL_TEXT, COL_BG);
  // Stop WiFi (and the web server) first -- the driver keeps state in
  // the partition being erased.
  if (serverStarted) { server.stop(); serverStarted = false; }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(200);
  const esp_partition_t *np = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
  if (np) esp_partition_erase_range(np, 0, np->size);
  delay(200);
  ESP.restart();   // NVS re-initialises empty; settings come back from SD (#17) or defaults
}

void handleRepairTap(int x, int y) {
  (void)x;
  int by = repairBtnY();
  if (y >= by && y < by + 44) { doWifiRepair(); return; }
  if (y >= by + 56 && y < by + 100) { screenState = SCR_SYSTEM; needRedraw = true; return; }
  if (y < HEADER_H && x < 110) { screenState = SCR_SYSTEM; needRedraw = true; return; }   // Top
}

void drawNoSd() {
  tft.fillScreen(COL_BG);
  drawHeader(deviceName);
  printCentered(SCR_H * 22 / 100, "No SD card", 4, COL_ERR, COL_BG);
  // Both buttons sit BELOW wherever the wrapped text actually ends.
  // v1.7: a second button, "Top page", goes under Retry. The fixed body
  // text wraps to 4 lines at this width (endY = 182), so the Retry clamp
  // caps at 208 with room to spare: Retry 196..239, gap, Top 250..293 --
  // both clear of the text above and the screen bottom (320).
  int endY = drawWrapped(10, SCR_H * 34 / 100, SCR_W - 20, "SD mount failed. Apps live in /CYD-Launcher/ on the card. Insert a card and tap Retry.", COL_TEXT);
  int by = endY + 14;
  if (by < 196 && SCR_H >= 320) by = 196;
  if (by > SCR_H - 112) by = SCR_H - 112;   // v1.14: clamp follows the live height
  noSdBtnY = by;
  noSdTopY = by + 50;
  tft.fillRoundRect(8, by, SCR_W - 16, 44, 6, COL_OK);
  printCentered(by + (44 - 26) / 2, "Retry", 4, COL_TEXT, COL_OK);
  tft.fillRoundRect(8, noSdTopY, SCR_W - 16, 44, 6, COL_HDR);
  tft.drawRoundRect(8, noSdTopY, SCR_W - 16, 44, 6, COL_SEP);
  printCentered(noSdTopY + (44 - 26) / 2, "Top page", 4, COL_TEXT, COL_HDR);
}

// Message footer zones (v1.7): shared by drawMessageScreen() and the
// SCR_MESSAGE tap handler. Left zone (x < MSG_FT_TOP_W) is "< Top" and
// ALWAYS goes to the front page; the right zone is "OK >" and goes to
// msgReturn. When msgReturn IS the menu, only "< Top" is drawn and the
// whole band acts as Top.
#define MSG_FT_TOP_W 120

void drawMessageScreen() {
  tft.fillScreen(COL_BG);
  drawHeader(msgTitle);
  // Body: drawWrapped caps at 9 lines from y=60, so it ends by y=222 --
  // well clear of the footer at y=284.
  drawWrapped(10, 60, SCR_W - 20, msgBody, COL_TEXT);
  int y = SCR_H - FOOTER_H;
  tft.fillRect(0, y, SCR_W, FOOTER_H, COL_HDR);
  tft.drawLine(0, y, SCR_W, y, COL_SEP);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(10, y + 10); tft.print("< Top");
  if (msgReturn != SCR_MENU) {
    tft.drawLine(MSG_FT_TOP_W, y + 4, MSG_FT_TOP_W, SCR_H - 4, COL_SEP);
    String ok = "OK >";
    tft.setCursor(SCR_W - 10 - tft.textWidth(ok), y + 10); tft.print(ok);
  }
}

void drawLaunching(const char *name, int pct) {
  // v1.9 DIFFERENTIAL redraw: launchApp calls this on every progress
  // step while the bin copies, and a full repaint per call made the
  // screen flash badly. The static text paints ONCE (first call, or a
  // fresh launch whose pct restarts below the last one); after that
  // only the pixels that change are touched -- the newly grown slice
  // of the progress bar and the % figure's own band.
  static int lastPct = -1;
  static int barY = 178;   // v1.14: set from the live height on first paint
  if (lastPct < 0 || pct < lastPct) {
    tft.fillScreen(COL_BG);
    printCentered(SCR_H * 30 / 100, "Launching", 4, COL_TEXT, COL_BG);
    printCenteredFit(SCR_H * 40 / 100, name, COL_TEXT, COL_BG);
    barY = SCR_H * 55 / 100;
    tft.drawRect(10, barY, SCR_W - 20, 18, COL_SEP);
    // Two deliberate centered lines (v1.0 printed one line that wrapped
    // mid-sentence at the screen edge).
    printCentered(SCR_H * 72 / 100, "Copying from SD...", 2, COL_DIM, COL_BG);
    printCentered(SCR_H * 79 / 100, "Do not power off.", 2, COL_DIM, COL_BG);
    lastPct = -1;   // force the bar/% update below to paint from zero
  }
  if (pct != lastPct) {
    int total = SCR_W - 24;
    int wOld = lastPct < 0 ? 0 : total * lastPct / 100;
    int wNew = total * pct / 100;
    if (wNew > wOld) tft.fillRect(12 + wOld, barY + 2, wNew - wOld, 14, COL_ACCENT);
    tft.fillRect(0, SCR_H * 64 / 100, SCR_W, 16, COL_BG);   // clear only the % band
    char pc[8];
    snprintf(pc, sizeof(pc), "%d%%", pct);
    printCentered(SCR_H * 64 / 100, pc, 2, COL_TEXT, COL_BG);
    lastPct = pct;
  }
}

void drawCurrent() {
  switch (screenState) {
    case SCR_MENU: drawMenu(); break;
    case SCR_SEARCHING: drawSearching(); break;
    case SCR_WIFI_LIST: drawWifiList(); break;
    case SCR_WIFI_PASS: drawWifiPass(); break;
    case SCR_UPLOAD_INFO: drawUploadInfo(); break;
    case SCR_SYSTEM: drawSystem(); break;
    case SCR_ROTATION: drawRotation(); break;
    case SCR_ROT_CONFIRM: drawRotConfirm(); break;
    case SCR_REPAIR_CONFIRM: drawRepairConfirm(); break;
    case SCR_NO_SD: drawNoSd(); break;
    case SCR_MESSAGE: drawMessageScreen(); break;
    case SCR_LAUNCHING: break;   // drawn by launchApp itself
  }
  needRedraw = false;
}

// ============================================================================
//  SD app scanning: /CYD-Launcher/<folder>/app.bin + optional meta.txt.
//  Sorting (v1.7): Name mode = order.txt (one folder name per line) first,
//  rest alphabetical. Recent mode = lastLaunch descending, order.txt
//  ignored.
// ============================================================================
bool mountSd() {
  sdOk = SD.begin(SD_CS_PIN);
  return sdOk;
}

void parseMeta(const char *folder, AppInfo &a) {
  char path[96];
  snprintf(path, sizeof(path), "/CYD-Launcher/%s/meta.txt", folder);
  File f = SD.open(path);
  if (!f) return;
  char line[96];
  while (f.available()) {
    int n = 0;
    int ch;
    while ((ch = f.read()) >= 0 && ch != '\n' && n < 94) line[n++] = (char)ch;
    line[n] = 0;
    if (strncmp(line, "name=", 5) == 0) {
      strncpy(a.name, line + 5, sizeof(a.name) - 1); a.name[sizeof(a.name) - 1] = 0;
      int L = strlen(a.name); if (L && a.name[L - 1] == '\r') a.name[L - 1] = 0;
    } else if (strncmp(line, "version=", 8) == 0) {
      strncpy(a.version, line + 8, sizeof(a.version) - 1); a.version[sizeof(a.version) - 1] = 0;
      int L = strlen(a.version); if (L && a.version[L - 1] == '\r') a.version[L - 1] = 0;
    }
  }
  f.close();
}

int orderIndexOf(const char *folder) {
  File f = SD.open("/CYD-Launcher/order.txt");
  if (!f) return 1000;
  char line[48];
  int idx = 0;
  while (f.available()) {
    int n = 0; int ch;
    while ((ch = f.read()) >= 0 && ch != '\n' && n < 46) line[n++] = (char)ch;
    line[n] = 0;
    int L = strlen(line); if (L && line[L - 1] == '\r') line[L - 1] = 0;
    if (strcmp(line, folder) == 0) { f.close(); return idx; }
    idx++;
  }
  f.close();
  return 1000;
}

void scanApps() {
  appCount = 0; totalAppBytes = 0;
  if (!sdOk) return;
  if (!SD.exists("/CYD-Launcher")) SD.mkdir("/CYD-Launcher");
  File root = SD.open("/CYD-Launcher");
  if (!root) return;
  File entry;
  while ((entry = root.openNextFile()) && appCount < MAX_APPS) {
    if (entry.isDirectory()) {
      char folder[40];
      strncpy(folder, entry.name(), sizeof(folder) - 1); folder[sizeof(folder) - 1] = 0;
      // entry.name() may return a full path on some cores; keep basename.
      char *slash = strrchr(folder, '/');
      if (slash) memmove(folder, slash + 1, strlen(slash + 1) + 1);
      char binPath[96];
      snprintf(binPath, sizeof(binPath), "/CYD-Launcher/%s/app.bin", folder);
      File bin = SD.open(binPath);
      if (bin) {
        AppInfo &a = apps[appCount];
        memset(&a, 0, sizeof(a));
        strncpy(a.folder, folder, sizeof(a.folder) - 1);
        strncpy(a.name, folder, sizeof(a.name) - 1);
        a.size = bin.size();
        // v1.15 (#19): scan-time sanity -- a bin that can never launch
        // (empty, bad magic byte, bigger than the OTA slot) is marked
        // now, not only after failed launches.
        {
          const esp_partition_t *np = esp_ota_get_next_update_partition(NULL);
          uint8_t b0 = 0;
          if (a.size > 0) bin.read(&b0, 1);
          a.badBin = (a.size == 0) || (b0 != 0xE9) || (np && a.size > np->size);
        }
        bin.close();
        parseMeta(folder, a);
        a.failed = getFailedFlag(folder);
        a.lastLaunch = getLastLaunch(folder);
        totalAppBytes += a.size;
        appCount++;
      }
    }
    entry.close();
  }
  root.close();
  if (sortMode == 1) {
    // v1.7 Recent sort: lastLaunch descending (never-launched = 0, so
    // they sink to the bottom), ties alphabetical by folder. order.txt
    // is IGNORED in this mode.
    for (int i = 0; i < appCount - 1; i++)
      for (int j = i + 1; j < appCount; j++) {
        bool swap = (apps[j].lastLaunch > apps[i].lastLaunch) ||
                    (apps[j].lastLaunch == apps[i].lastLaunch && strcmp(apps[j].folder, apps[i].folder) < 0);
        if (swap) { AppInfo t = apps[i]; apps[i] = apps[j]; apps[j] = t; }
      }
  } else {
    // Name sort (default): order.txt index first, then alphabetical.
    for (int i = 0; i < appCount - 1; i++)
      for (int j = i + 1; j < appCount; j++) {
        int oi = orderIndexOf(apps[i].folder), oj = orderIndexOf(apps[j].folder);
        bool swap = (oj < oi) || (oi == oj && strcmp(apps[j].folder, apps[i].folder) < 0);
        if (swap) { AppInfo t = apps[i]; apps[i] = apps[j]; apps[j] = t; }
      }
  }
  if (menuPage >= menuPages()) menuPage = menuPages() - 1;
}

// ============================================================================
//  WiFi -- join home WiFi only (no AP mode). Up to 6 saved networks in NVS.
// ============================================================================
void loadWifiCreds() {
  wifiCount = 0;
  prefs.begin("launcher", true);
  for (int i = 0; i < MAX_WIFI; i++) {
    char ks[8], kp[8];
    snprintf(ks, sizeof(ks), "w%ds", i);
    snprintf(kp, sizeof(kp), "w%dp", i);
    String s = prefs.getString(ks, "");
    if (s.length() == 0) continue;
    strncpy(wifiCreds[wifiCount].ssid, s.c_str(), 32);
    String p = prefs.getString(kp, "");
    strncpy(wifiCreds[wifiCount].pass, p.c_str(), 64);
    wifiCount++;
  }
  prefs.end();
}

void saveWifiCred(const char *ssid, const char *pass) {
  int slot = -1;
  for (int i = 0; i < wifiCount; i++) if (strcmp(wifiCreds[i].ssid, ssid) == 0) slot = i;
  if (slot < 0) {
    if (wifiCount < MAX_WIFI) slot = wifiCount++;
    else slot = 0;   // replace oldest slot
    strncpy(wifiCreds[slot].ssid, ssid, 32); wifiCreds[slot].ssid[32] = 0;
  }
  strncpy(wifiCreds[slot].pass, pass, 64); wifiCreds[slot].pass[64] = 0;
  prefs.begin("launcher", false);
  for (int i = 0; i < MAX_WIFI; i++) {
    char ks[8], kp[8];
    snprintf(ks, sizeof(ks), "w%ds", i);
    snprintf(kp, sizeof(kp), "w%dp", i);
    if (i < wifiCount) { prefs.putString(ks, wifiCreds[i].ssid); prefs.putString(kp, wifiCreds[i].pass); }
    else { prefs.remove(ks); prefs.remove(kp); }
  }
  prefs.putInt("lastGood", slot);
  prefs.end();
  lastGoodWifi = slot;
  exportSettings();   // v1.15 (#17)
}

bool tryConnect(const char *ssid, const char *pass, unsigned long timeoutMs) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass);
  unsigned long t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (WiFi.status() == WL_CONNECTED) return true;
    delay(200);
  }
  WiFi.disconnect();
  return false;
}

void startServices() {
  if (serverStarted) return;
  setupServer();
  server.begin();
  serverStarted = true;
  if (MDNS.begin(mdnsHost)) MDNS.addService("http", "tcp", 80);
  setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1);
  tzset();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
}

bool connectSavedWifi() {
  for (int n = 0; n < wifiCount; n++) {
    int i = (lastGoodWifi + n) % wifiCount;
    if (tryConnect(wifiCreds[i].ssid, wifiCreds[i].pass, 12000)) {
      wifiConnected = true;
      lastGoodWifi = i;
      prefs.begin("launcher", false); prefs.putInt("lastGood", i); prefs.end();
      exportSettings();   // v1.15 (#17)
      startServices();
      return true;
    }
  }
  wifiConnected = (WiFi.status() == WL_CONNECTED);
  return wifiConnected;
}

// v1.2: ASYNC scan. startWifiScan() kicks off scanNetworks(true) and shows
// SCR_SEARCHING; loop() polls WiFi.scanComplete() -- in the real core that
// returns WIFI_SCAN_RUNNING (-1) while scanning, WIFI_SCAN_FAILED (-2) on
// failure, and >= 0 (the network count) when done. The old blocking
// scanNetworks() froze the screen for 2-3 s with no feedback.
void startWifiScan() {
  WiFi.mode(WIFI_STA);
  WiFi.scanDelete();          // clear any stale results
  scanCount = 0;
  wifiListPage = 0;
  WiFi.scanNetworks(true);    // async; result polled from loop()
  scanInProgress = true;
  scanStartMs = millis();
  screenState = SCR_SEARCHING;
  needRedraw = true;
}

// Called from loop() when scanComplete() reports n >= 0 networks. Copies
// the results out BEFORE scanDelete() clears them. Only switches the
// screen if the searching screen is showing -- if a message (e.g. the
// "Connect WiFi first" note) is up, the results wait behind it and its
// OK tap lands on the list.
void finishScan(int n) {
  scanInProgress = false;
  scanCount = n;
  if (scanCount > MAX_SCAN) scanCount = MAX_SCAN;
  for (int i = 0; i < scanCount; i++) {
    strncpy(scanSsid[i], WiFi.SSID(i).c_str(), 32); scanSsid[i][32] = 0;
    scanRssi[i] = WiFi.RSSI(i);
    scanEnc[i] = (int)WiFi.encryptionType(i);
  }
  WiFi.scanDelete();
  wifiListPage = 0;
  if (screenState == SCR_SEARCHING) {
    screenState = SCR_WIFI_LIST;
    needRedraw = true;
  }
}

// ============================================================================
//  Launch: sanity check (feature 1), launch bookkeeping (feature 2 -- the
//  failed verdict itself is made at the next boot, see evaluateReturn()), copy
//  SD -> next OTA partition via Update, reboot. Restart returns to the
//  launcher via OTA rollback (see README -- it is NOT guaranteed if the
//  launched app marks itself valid or does its own OTA).
// ============================================================================
bool sanityCheckBin(const char *path, uint32_t &sizeOut, char *reason, int reasonLen) {
  File f = SD.open(path);
  if (!f) { snprintf(reason, reasonLen, "app.bin not found"); return false; }
  sizeOut = f.size();
  const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
  uint32_t partSize = part ? part->size : 0;
  if (sizeOut == 0) { f.close(); snprintf(reason, reasonLen, "app.bin is empty"); return false; }
  if (partSize && sizeOut > partSize) {
    f.close(); snprintf(reason, reasonLen, "Too big for OTA partition (%lu KB)", (unsigned long)(sizeOut / 1024)); return false;
  }
  int first = f.read();
  f.close();
  if (first != 0xE9) { snprintf(reason, reasonLen, "Not an ESP32 image (bad first byte)"); return false; }
  return true;
}

void launchApp(int idx) {
  AppInfo &a = apps[idx];
  char path[96];
  snprintf(path, sizeof(path), "/CYD-Launcher/%s/app.bin", a.folder);
  uint32_t size = 0; char reason[80] = "";
  if (!sanityCheckBin(path, size, reason, sizeof(reason))) {
    char body[160];
    snprintf(body, sizeof(body), "%s: %s", a.name, reason);
    showMessage("Invalid .bin", body, SCR_MENU);
    return;
  }
  // Feature 2 (fixed in v1.12): a launch only RECORDS itself here -- when
  // it happened (NTP epoch, 0 if the clock was not synced yet) and that a
  // return is now expected. Whether the app actually failed is judged at
  // the NEXT boot by evaluateReturn(): only a QUICK return (back within
  // about 2 minutes) counts against the app, and 3 quick returns in a row
  // mark it "! failed"; a long run clears the count. Before v1.12 the
  // count was bumped at launch time, so launching the same app three
  // times in a row across perfectly healthy uses marked it failed.
  // v1.7: the same NVS session also records recency -- the persisted
  // launch counter, this app's last-launch value, and the lastAppFolder
  // global behind the menu's "last" marker and the Recent sort.
  {
    prefs.begin("launcher", false);
    prefs.putString("lastApp", a.folder);
    prefs.putInt("expectRet", 1);
    time_t lt = time(nullptr);
    prefs.putInt("launchEpoch", lt > 1700000000 ? (int)lt : 0);
    launchCounter++;
    prefs.putInt("lcCtr", (int)launchCounter);
    prefs.end();
    strncpy(lastAppFolder, a.folder, sizeof(lastAppFolder) - 1);
    lastAppFolder[sizeof(lastAppFolder) - 1] = 0;
    setLastLaunch(a.folder, launchCounter);
    a.lastLaunch = launchCounter;
  }
  screenState = SCR_LAUNCHING;
  drawLaunching(a.name, 0);
  File f = SD.open(path);
  if (!f) { showMessage("Launch failed", "Could not open app.bin", SCR_MENU); return; }
  if (!Update.begin(size)) {
    f.close();
    showMessage("Launch failed", Update.errorString(), SCR_MENU);
    return;
  }
  uint8_t buf[4096];
  uint32_t done = 0;
  int lastPct = -1;
  while (done < size) {
    int avail = f.available();
    if (avail <= 0) break;
    int want = (int)sizeof(buf);
    if (want > avail) want = avail;
    int got = f.read(buf, want);
    if (got <= 0) break;
    if (Update.write(buf, got) != (size_t)got) break;
    done += got;
    int pct = size ? (int)(done * 100 / size) : 100;
    if (pct != lastPct) { drawLaunching(a.name, pct); lastPct = pct; }
  }
  f.close();
  if (done != size || !Update.end(true)) {
    showMessage("Launch failed", Update.errorString(), SCR_MENU);
    return;
  }
  logEvent("launch %s", a.folder);   // v1.15 (#20)
  delay(300);
  ESP.restart();   // Update set the boot partition to the new app.
}

// ============================================================================
//  Web server -- plain dark HTML. ALL destructive actions use server-side
//  confirm pages (never JavaScript confirm()). All POSTs need the session
//  PIN shown on the device's front page banner and Upload screen (feature 9).
// ============================================================================
// PIN check (feature 9): the form field OR the lpin cookie set by the
// top-banner PIN form (/setpin) -- either must match the session PIN.
bool pinCookieOk() {
  // v1.11: the cookie holds the random session TOKEN (never the PIN),
  // it dies with a lockout, and it expires 30 minutes after issue.
  if (pinLocked) return false;
  if (sessionToken[0] == 0) return false;
  if (millis() - tokenIssuedMs > 1800000UL) return false;
  String c = server.header("Cookie");
  int i = c.indexOf("lpin=");
  if (i < 0) return false;
  String v = c.substring(i + 5);
  int semi = v.indexOf(';');
  if (semi >= 0) v = v.substring(0, semi);
  v.trim();
  return v == sessionToken;
}

bool pinOk() {
  if (pinLocked) return false;
  if (sessionPin[0] == 0) return false;
  if (server.arg("pin") == sessionPin) { pinFailCount = 0; return true; }
  return pinCookieOk();
}

// Banner PIN form target: on a correct PIN, set the lpin cookie and go
// back to the app list. Works with zero JavaScript.
void handleSetPin() {
  String p = server.arg("pin");
  if (!pinLocked && sessionPin[0] && p == sessionPin) {
    pinFailCount = 0;
    // v1.11: issue a random session token -- the cookie carries the
    // token, never the PIN, and it expires after 30 minutes.
    snprintf(sessionToken, sizeof(sessionToken), "%08x%08x",
             (unsigned)esp_random(), (unsigned)esp_random());
    tokenIssuedMs = millis();
    String ck = String("lpin=") + sessionToken + "; Path=/; Max-Age=1800";
    server.sendHeader("Set-Cookie", ck.c_str());
    // v1.15 (#15): back to the main page -- the accepted result shows
    // inline there (plus the banner's green Connected marker), not on
    // a separate "Connected" page (the v1.9 behaviour this replaces).
    server.sendHeader("Location", "/?pin=ok");
    server.send(302, "text/plain", "");
  } else {
    // v1.15 (#15): a wrong PIN also lands back on the main page with
    // the result inline. Count the guess exactly as sendPinError()
    // does, so the 5-guess lockout still applies to /setpin.
    if (!pinLocked && sessionPin[0]) {
      String p = server.arg("pin");
      if (p.length() && !(p == sessionPin)) {
        pinFailCount++;
        if (pinFailCount >= 5) pinLocked = true;
      }
    }
    server.sendHeader("Location", "/?pin=bad");
    server.send(302, "text/plain", "");
  }
}

void webPageHead(String &h, const char *title) {
  h = "<!DOCTYPE html><html><head><meta charset='utf-8'>"
      "<meta name='viewport' content='width=device-width, initial-scale=1'>"
      "<title>CYD-Launcher</title><style>"
      "*{box-sizing:border-box}"
      "body{background:#0f1115;color:#eee;margin:0;padding:12px;"
      "font-family:-apple-system,'Segoe UI',Roboto,Helvetica,Arial,sans-serif}"
      ".wrap{max-width:720px;margin:0 auto}"
      "header{background:#1a1e27;border-radius:10px;padding:12px 14px;margin-bottom:12px}"
      "header h2{margin:0 0 10px;font-size:20px}"
      ".card{background:#1a1e27;border:1px solid #2a2f3a;border-radius:10px;padding:14px;margin-bottom:12px}"
      ".card h3{margin:0 0 10px;font-size:16px}"
      "a{color:#7db4ff}"
      ".tblwrap{overflow-x:auto}"
      "table{border-collapse:collapse;width:100%}"
      "td,th{border-bottom:1px solid #2a2f3a;padding:7px 8px;text-align:left;white-space:nowrap}"
      "tr:nth-child(even) td{background:#171b23}"
      "label{display:block;margin:10px 0 4px;font-size:14px;color:#c9d1e0}"
      "input,textarea{width:100%;background:#0f1115;color:#eee;border:1px solid #3a4152;"
      "border-radius:6px;padding:9px;font-size:16px}"
      "input[type=file]{padding:6px}"
      "input[type=submit],button{width:100%;background:#2f9e5f;color:#fff;border:0;"
      "padding:11px 14px;border-radius:8px;font-size:16px;margin-top:12px;cursor:pointer}"
      "input.danger,button.danger{background:#b3352c}"
      ".warn{color:#ffb84d}.err{color:#ff8080}.ok{color:#8dff8d}.dim{color:#9aa3b5}"
      ".pinrow{display:flex;gap:8px}"
      ".pinrow input{flex:1}"
      ".pinrow input[type=submit]{width:auto;margin-top:0}"
      "progress{width:100%;height:18px}"
      "pre{background:#0f1115;border:1px solid #3a4152;border-radius:6px;padding:10px;"
      "overflow-x:auto;font-size:13px;line-height:1.45;white-space:pre}"
      "</style></head><body><div class='wrap'>";
  // Top banner on EVERY page: title + the one PIN field for the page.
  // Forms carry a hidden pin field; the script in webPageFoot copies this
  // value into them on submit, and the Set PIN button (a real form POST
  // to /setpin) sets a cookie so it also works with JavaScript off.
  h += "<header><h2>"; h += title; h += "</h2>"
       "<form method='POST' action='/setpin' class='pinrow'>"
       "<input id='pinTop' name='pin' inputmode='numeric' autocomplete='off' "
       "placeholder='PIN (from CYD front page)'";
  // v1.11: the PIN is NEVER pre-filled into the page (it used to be,
  // whenever the cookie was valid). A green Connected marker shows the
  // session state instead.
  h += "><input type='submit' value='Set PIN'></form>";
  if (pinCookieOk()) h += "<span class='ok' id='pinConnected'>Connected</span>";
  h += "</header>";
}

void webPageFoot(String &h) {
  h += "<script>"
       "var pt=document.getElementById('pinTop');"
       "function syncPin(){var v=pt?pt.value:'';"
       "var hs=document.querySelectorAll('input[type=hidden][name=pin]');"
       "for(var i=0;i<hs.length;i++)hs[i].value=v;return v;}"
       "if(pt)pt.addEventListener('input',syncPin);"
       // Upload progress: intercept .upload-form submits, send via XHR so
       // xhr.upload.onprogress can drive the .upstat bar. If XHR/FormData
       // are unavailable the form submits normally (no-JS fallback).
       "var fs=document.querySelectorAll('form.upload-form');"
       "for(var f=0;f<fs.length;f++){(function(form){"
       "form.addEventListener('submit',function(e){"
       "if(!window.XMLHttpRequest||!window.FormData)return;"
       "e.preventDefault();var pv=syncPin();"
       // v1.13 (#8): tell the device the file's size BEFORE the file
       // itself (the hidden fsize field sits ahead of the file field),
       // so its Uploading screen can show a real percentage.
       "var fi=form.querySelector('input[type=file]');"
       "var fsf=form.querySelector('input[name=fsize]');"
       "if(fsf&&fi&&fi.files&&fi.files.length)fsf.value=fi.files[0].size;"
       // v1.13 (#7): no typed PIN and no live session? Stop BEFORE any
       // transfer -- the old flow uploaded the whole file and only then
       // said "PIN needed", which looked like a successful replace.
       "if(!pv&&!document.getElementById('pinConnected')){"
       "var bx=form.querySelector('.upstat');"
       "if(bx)bx.innerHTML='<p class=err>Enter the PIN in the banner at the top first (tap Set PIN), then upload.</p>';return;}"
       // v1.15 (#14): only <Sketch>.ino.bin may be uploaded -- stop a
       // wrong-named file here, before any transfer (the device checks
       // the name again on its side).
       "var fn=fi&&fi.files&&fi.files.length?fi.files[0].name:'';"
       "if(fn&&fn.toLowerCase().slice(-8)!='.ino.bin'){"
       "var bx2=form.querySelector('.upstat');"
       "if(bx2)bx2.innerHTML='<p class=err>That is not an exported app binary - pick the file named &lt;Sketch&gt;.ino.bin (IDE: Sketch, Export Compiled Binary).</p>';return;}"
       "var btn=form.querySelector('input[type=submit]');"
       "var box=form.querySelector('.upstat');"
       "if(btn){btn.disabled=true;btn.value='Uploading...';}"
       "if(box)box.innerHTML='<progress value=\"0\" max=\"100\"></progress><div class=\"dim\">0%</div>';"
       "var xhr=new XMLHttpRequest();"
       "xhr.open(form.method,form.action);"
       "xhr.upload.onprogress=function(ev){"
       "if(ev.lengthComputable&&box){var pc=Math.round(ev.loaded*100/ev.total);"
       "box.innerHTML='<progress value=\"'+pc+'\" max=\"100\"></progress><div class=\"dim\">'"
       "+pc+'% - '+Math.round(ev.loaded/1024)+' / '+Math.round(ev.total/1024)+' KB</div>';}};"
       "xhr.onload=function(){var t=xhr.responseText||'';"
       "if(t.indexOf('Back to app list')>=0){"
       "if(box)box.innerHTML='<p>Done - returning to app list...</p>';"
       "setTimeout(function(){location='/';},600);}"
       "else{document.open();document.write(t);document.close();}};"
       "xhr.onerror=function(){"
       "if(box)box.innerHTML='<p class=\"err\">Upload failed - check WiFi and try again.</p>';"
       "if(btn){btn.disabled=false;btn.value='Retry upload';}};"
       "xhr.send(new FormData(form));"
       "});})(fs[f]);}"
       "</script></div></body></html>";
}

void sendBackToRoot() {
  String h;
  webPageHead(h, "Done");
  h += "<div class='card'><p>Done. <a href='/'>Back to app list</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

void sendPinError() {
  // v1.11: count GUESSES -- requests that actually supplied a wrong PIN.
  // Requests with no PIN supplied (e.g. a form sent after the 30-minute
  // token expired) are not guesses and never count. At 5 guesses the web
  // locks; only a power reset clears it (pinLocked is RAM-only).
  if (!pinLocked && sessionPin[0]) {
    String p = server.arg("pin");
    if (p.length() && !(p == sessionPin)) {
      pinFailCount++;
      if (pinFailCount >= 5) pinLocked = true;
    }
  }
  String h;
  webPageHead(h, "PIN needed");
  h += "<div class='card'>";
  if (pinLocked)
    h += "<p class='err'>Too many wrong PIN attempts -- web access is LOCKED. Only a power reset of the CYD clears this.</p>";
  else if (sessionPin[0] == 0)
    h += "<p class='err'>No PIN is set on the device yet. Restart the CYD -- the PIN appears in small text at the top of its front page.</p>";
  else {
    h += "<p class='err'>Wrong PIN, or your connection expired (30 minutes). The PIN is in small text at the top of the CYD's front page (and big on its Upload page). Enter it in the banner at the top of this page (tap Set PIN), then try again.</p>";
    if (pinFailCount > 0) { h += "<p class='warn'>Wrong guesses so far: "; h += String(pinFailCount); h += " of 5 -- at 5 the web locks until the CYD is power-reset.</p>"; }
  }
  h += "<p><a href='/'>Back</a></p></div>";
  webPageFoot(h);
  server.send(403, "text/html", h);
}

void handleRoot() {
  String h;
  String pgTitle = String(deviceName) + " v" FW_VERSION;   // v1.7: banner shows the device name
  webPageHead(h, pgTitle.c_str());
  // v1.15 (#15): the Set PIN result lands back here and shows inline.
  {
    String pinMsg = server.arg("pin");
    if (pinMsg == "ok") {
      h += "<div class='card'><p class='ok'>PIN accepted. This browser can now upload and manage apps for the next 30 minutes.</p></div>";
    } else if (pinMsg == "bad") {
      h += "<div class='card'>";
      if (pinLocked)
        h += "<p class='err'>Too many wrong PIN attempts -- web access is LOCKED. Only a power reset of the CYD clears this.</p>";
      else if (sessionPin[0] == 0)
        h += "<p class='err'>No PIN is set on the device yet. Restart the CYD -- the PIN appears in small text at the top of its front page.</p>";
      else {
        h += "<p class='err'>PIN incorrect. The PIN is in small text at the top of the CYD's front page (and big on its Upload page).</p>";
        if (pinFailCount > 0) { h += "<p class='warn'>Wrong guesses so far: "; h += String(pinFailCount); h += " of 5 -- at 5 the web locks until the CYD is power-reset.</p>"; }
      }
      h += "</div>";
    }
  }
  h += "<div class='card'><h3>Apps on SD</h3>";
  if (appCount == 0) h += "<p>No apps yet. Upload one below.</p>";
  else {
    h += "<div class='tblwrap'><table><tr><th>Name</th><th>Folder</th><th>Ver</th><th>Size</th><th></th><th>Actions</th></tr>";
    for (int i = 0; i < appCount; i++) {
      h += "<tr><td>"; h += apps[i].name;
      if (apps[i].badBin) h += " <span class='err'>! bad bin</span>";
      else if (apps[i].failed) h += " <span class='warn'>! failed</span>";
      h += "</td><td>"; h += apps[i].folder;
      h += "</td><td>"; h += apps[i].version;
      h += "</td><td>"; h += String((int)(apps[i].size / 1024)); h += " KB</td>";
      h += "<td><a href='/download?app="; h += apps[i].folder; h += "'>Download</a></td>";
      h += "<td><a href='/replaceform?app="; h += apps[i].folder; h += "'>Update</a> | ";
      h += "<a href='/delete?app="; h += apps[i].folder; h += "'>Delete</a></td></tr>";
    }
    h += "</table></div>";
  }
  h += "</div>";
  // Upload new app. v1.13 (#7/#8): the hidden PIN and file-size fields
  // come BEFORE the Binary field -- fields ahead of the file are parsed
  // by the time the file starts, so beginStagedUpload can check the PIN
  // and learn the total size up front. (v1.2 had the Binary first; the
  // fields after it -- name/version/folder -- are still read by the POST
  // handler afterwards, see the upload plumbing.) The hidden PIN is
  // filled from the top banner -- see webPageFoot.
  h += "<div class='card'><h3>Upload new app</h3>"
       "<form class='upload-form' method='POST' action='/upload' enctype='multipart/form-data'>"
       "<input type='hidden' name='pin'>"
       "<input type='hidden' name='fsize'>"
       "<label>Binary (.ino.bin)</label><input type='file' name='file'>"
       "<label>Display name</label><input name='name'>"
       "<label>Version</label><input name='version'>"
       "<label>Folder (blank = from name)</label><input name='folder'>"
       "<div class='upstat'></div>"
       "<input type='submit' value='Upload'></form></div>";
  // v1.14 (#12): the old "Rename / set version" card is gone -- each
  // app's Update page (the Update link in the list above) does name,
  // version and .bin in one place now.
  // Reorder: textarea, one folder per line (feature 12, simple version)
  h += "<div class='card'><h3>Menu order</h3><form method='POST' action='/order'>"
       "<label>Folder names, one per line</label>"
       "<textarea name='order' rows='8'>";
  for (int i = 0; i < appCount; i++) { h += apps[i].folder; h += "\n"; }
  h += "</textarea><input type='hidden' name='pin'>"
       "<input type='submit' value='Save order'></form></div>";
  // App check (v1.7 D4): read-only sanity check of every bin on the card.
  h += "<div class='card'><h3>App check</h3>"
       "<p>Re-run the .bin sanity check on every app on the SD card "
       "(exists, fits the OTA partition, first byte 0xE9).</p>"
       "<p><a href='/checkall'>Check all bins</a></p>"
       // v1.15 (#20): the on-card launch log (boots, launches, returns).
       "<p><a href='/log'>Launch log</a></p></div>";
  // Hold to launch (v1.10): the firm-tap duration as a web setting too.
  // 0 = a plain tap launches. Same presets as the CYD Options row.
  h += "<div class='card'><h3>Hold to launch</h3>"
       "<form method='POST' action='/holdsetting'>"
       "<label>How long a press on an app's name must be held to launch it</label>"
       "<select name='holdms'>";
  for (unsigned int i = 0; i < sizeof(HOLD_PRESETS) / sizeof(HOLD_PRESETS[0]); i++) {
    h += "<option value='"; h += String(HOLD_PRESETS[i]); h += "'";
    if (HOLD_PRESETS[i] == holdMs) h += " selected";
    h += ">"; h += holdLabel(HOLD_PRESETS[i]); h += "</option>";
  }
  h += "</select>"
       "<input type='hidden' name='pin'>"
       "<input type='submit' value='Save hold time'></form>"
       "<p class='dim'>Set it to Tap and apps launch with a normal touch, no hold. "
       "The same setting lives on the CYD under Options.</p></div>";
  // Device name (v1.7 D5): rename applies to the on-device title at once;
  // the mDNS web address changes after a restart.
  h += "<div class='card'><h3>Device name</h3>"
       "<form method='POST' action='/renamedevice'>"
       "<label>Device name (shown as the title on the CYD)</label>"
       "<input name='name' maxlength='24' value='"; h += deviceName; h += "'>"
       "<input type='hidden' name='pin'>"
       "<input type='submit' value='Rename device'></form>"
       "<p class='dim'>The title changes at once. The web address (currently http://";
  h += mdnsHost; h += ".local) changes to match the new name after a restart.</p></div>";
  // Return-snippet reference for new apps (v1.3)
  h += "<div class='card'><h3>Making a new app?</h3>"
       "<p>Apps launched from here need the return snippet pasted in, so a "
       "power cycle comes back to the Launcher. <a href='/snippet'>View the snippet</a> "
       "(or <a href='/snippet.txt'>plain text</a> to copy).</p></div>";
  // v1.11: the Launcher itself is updated physically (USB) only -- there
  // is deliberately no web self-update.
  h += "<div class='card'><h3>Update CYD-Launcher itself</h3>"
       "<p class='dim'>Launcher updates are done over USB from the Arduino IDE -- "
       "there is no web update for the Launcher itself, on purpose.</p></div>";
  // SD info (feature 6)
  h += "<div class='card'><p class='dim'>SD: total "; h += String((int)(SD.totalBytes() / 1048576));
  h += " MB, used "; h += String((int)(SD.usedBytes() / 1048576));
  h += " MB, free "; h += String((int)((SD.totalBytes() - SD.usedBytes()) / 1048576));
  h += " MB. Apps: "; h += String(appCount);
  h += ", total app size "; h += String((int)(totalAppBytes / 1024)); h += " KB.</p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

// v1.7 D4: check every app on the card with the same sanity check used
// before a launch. Read-only, so no PIN (GET).
void handleCheckAll() {
  String h;
  webPageHead(h, "App check");
  if (appCount == 0) {
    h += "<div class='card'><p>No apps on the card.</p></div>";
  }
  for (int i = 0; i < appCount; i++) {
    char path[96];
    snprintf(path, sizeof(path), "/CYD-Launcher/%s/app.bin", apps[i].folder);
    uint32_t sz = 0; char reason[96] = "";
    bool ok = sanityCheckBin(path, sz, reason, sizeof(reason));
    h += "<div class='card'><p><b>"; h += apps[i].name;
    h += "</b> <span class='dim'>("; h += apps[i].folder; h += ")</span> - ";
    if (ok) {
      h += "<b>OK</b>, "; h += String((int)(sz / 1024)); h += " KB</p>";
    } else {
      h += "<span class='err'>INVALID: "; h += reason; h += "</span></p>";
    }
    h += "</div>";
  }
  h += "<div class='card'><p><a href='/'>Back to app list</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

// v1.15 (#20): show the on-card launch log (see logEvent). Read-only,
// like /checkall. Folder names in the log are ours, but escape HTML
// while streaming anyway.
void handleLog() {
  String h;
  webPageHead(h, "Launch log");
  h += "<div class='card'><h3>Launch log</h3>";
  File f = SD.open("/CYD-Launcher/log.txt", FILE_READ);
  if (!f) {
    h += "<p>No log yet.</p>";
  } else {
    h += "<pre>";
    while (f.available()) {
      char c = (char)f.read();
      if (c == '&') h += "&amp;";
      else if (c == '<') h += "&lt;";
      else if (c == '>') h += "&gt;";
      else h += c;
    }
    h += "</pre>";
    f.close();
  }
  h += "<p><a href='/'>Back to app list</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

// v1.7 D5: rename the device. The title (deviceName) changes at once; the
// mDNS host is re-derived and reported, but MDNS.begin already ran with
// the old host, so the new web address applies after a restart.
void handleRenameDevice() {
  if (!pinOk()) { sendPinError(); return; }
  String raw = server.arg("name");
  // Sanitize: printable ASCII 32..126 except <>& and quotes (quotes would
  // break the value='...' attribute the name is rendered into), trim
  // leading/trailing spaces, max 24 chars.
  String clean = "";
  for (unsigned int i = 0; i < raw.length(); i++) {
    char c = raw.charAt(i);
    if (c < 32 || c > 126) continue;
    if (c == '<' || c == '>' || c == '&' || c == '\'' || c == '"') continue;
    clean += c;
  }
  clean.trim();
  if (clean.length() > 24) clean = clean.substring(0, 24);
  clean.trim();
  if (clean.length() == 0) {
    String h; webPageHead(h, "Rename failed");
    h += "<div class='card'><p class='err'>That name is empty after removing invalid characters. Nothing was changed.</p>"
         "<p><a href='/'>Back</a></p></div>";
    webPageFoot(h);
    server.send(400, "text/html", h);
    return;
  }
  strncpy(deviceName, clean.c_str(), sizeof(deviceName) - 1);
  deviceName[sizeof(deviceName) - 1] = 0;
  deriveMdnsHost();
  prefs.begin("launcher", false);
  prefs.putString("devName", deviceName);
  prefs.end();
  exportSettings();   // v1.15 (#17)
  needRedraw = true;   // front-page title changes at once
  String h; webPageHead(h, "Device renamed");
  h += "<div class='card'><p>Device name is now <b>"; h += deviceName;
  h += "</b> -- the title on the CYD has changed at once.</p>"
       "<p>The new web address is <b>http://"; h += mdnsHost;
  h += ".local</b> -- it applies after you restart the CYD.</p>"
       "<p><a href='/'>Back to app list</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

void handleDownload() {
  String folder = server.arg("app");
  char path[96];
  snprintf(path, sizeof(path), "/CYD-Launcher/%s/app.bin", folder.c_str());
  File f = SD.open(path);
  if (!f) { server.send(404, "text/plain", "Not found"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=app.bin");
  uint8_t buf[4096];
  // Stream manually in chunks to keep heap use low.
  server.setContentLength(f.size());
  server.send(200, "application/octet-stream", "");
  while (f.available()) {
    int got = f.read(buf, sizeof(buf));
    if (got <= 0) break;
    server.sendContent((const char *)buf, got);
  }
  f.close();
}

void handleReplaceForm();   // defined below, used by setupServer()

// ---- upload plumbing (v1.2 staging flow) ------------------------------------
// The Binary field is now the FIRST field of the upload/replace forms (the
// user's ask), which flips the old assumption: in a multipart POST, fields
// that come AFTER the file are not parsed yet when the file starts, so at
// UPLOAD_FILE_START there are NO usable name/version/folder args. So:
//   - File start/write: stream to STAGING_PATH, track bytes + magic only.
//     For replace, the target folder rides in the POST URL (?app=<folder>)
//     -- URL args ARE available at file start -- and is validated against
//     the app list there.
//   - POST handler (all fields parsed by then): read name/version/folder,
//     derive the clean folder, run the magic/older-version checks, and
//     finalize by renaming the staging file into place.
// PIN is checked in the POST handlers (pinOk), never at file start, so its
// position in the form (hidden field / banner cookie) does not matter.

// Derive a safe folder name: keep [A-Za-z0-9_-], spaces -> '_'.
void deriveCleanFolder(const char *raw, char *out, int outLen) {
  int ci = 0;
  for (int i = 0; raw[i] && ci < outLen - 2; i++) {
    char c = raw[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') out[ci++] = c;
    else if (c == ' ' && ci > 0) out[ci++] = '_';
  }
  out[ci] = 0;
  if (ci == 0) strcpy(out, "App");
}

void beginStagedUpload(bool replace) {
  upBytes = 0; upBadMagic = false; upPendingConfirm = false; upIsReplace = replace;
  upAborted = false;   // v1.14 (#13)
  upBadName = false;   // v1.15 (#14)
  upFileSeen = true;
  upFolder[0] = 0; upName[0] = 0; upVersion[0] = 0;   // set later, in the POST handler
  upReplaceFolder[0] = 0;
  // v1.13 (#7): the PIN field now sits BEFORE the file field in the
  // forms, so it (and the session cookie, a header) can be judged NOW,
  // at the first chunk. When the PIN is already known-bad -- locked, or
  // no valid session and nothing typed -- the upload is rejected on the
  // spot: the on-screen Uploading overlay never appears, so a doomed
  // transfer no longer looks like a successful one on the device. The
  // chunks are still staged (harmless; the POST handler makes the final
  // call and an ignored staging file is cleaned up at boot), which
  // keeps a typed-PIN submission working exactly as before.
  upPinRejected = pinLocked || (!pinCookieOk() && server.arg("pin").length() == 0);
  // v1.15 (#14): only the IDE's exported binary -- <Sketch>.ino.bin --
  // may come up. Bootloader / partitions / merged bins carry other
  // names; they are rejected HERE, before the transfer: no overlay,
  // chunks discarded, and the POST handler answers with the reason.
  // (The web forms pre-check the name in JavaScript too; this is the
  // device-side backstop for no-JS posts.)
  {
    String fn = server.upload().filename;
    fn.toLowerCase();
    upBadName = !fn.endsWith(".ino.bin");
  }
  // v1.13 (#8): the file-size field also precedes the file, so the
  // Uploading screen can show a real percentage. 0 = not sent.
  upTotalBytes = (uint32_t)server.arg("fsize").toInt();
  if (replace) {
    String f = server.arg("app");   // query-string arg on the POST URL
    for (int i = 0; i < appCount; i++)
      if (f == apps[i].folder) {
        strncpy(upReplaceFolder, apps[i].folder, sizeof(upReplaceFolder) - 1);
        upReplaceFolder[sizeof(upReplaceFolder) - 1] = 0;
      }
  }
  // Device-side uploading overlay (flags only -- loop() draws). The final
  // display name isn't known yet, so label it by kind/target.
  if (replace && upReplaceFolder[0]) strncpy(upOverlayName, upReplaceFolder, sizeof(upOverlayName) - 1);
  else strncpy(upOverlayName, replace ? "app" : "new app", sizeof(upOverlayName) - 1);
  upOverlayName[sizeof(upOverlayName) - 1] = 0;
  upActive = !upPinRejected && !upBadName;   // v1.13 (#7): no overlay for a known-bad PIN; v1.15 (#14): or a wrong-named file
  upOverlayReset = true;   // v1.11: the overlay's statics paint once per upload
  upOverlayMs = 0;   // v1.5: first chunk draws the overlay immediately
  // Fresh staging file (also clears any abandoned previous upload).
  if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
  File f = SD.open(STAGING_PATH, FILE_WRITE);
  if (f) f.close();
}

void writeStagedChunk(uint8_t *buf, size_t len, bool first) {
  if (upAborted) return;   // v1.14 (#13): aborted on the CYD -- discard the rest
  if (upBadName) return;   // v1.15 (#14): not an .ino.bin -- discard the rest
  if (first && len > 0 && buf[0] != 0xE9) upBadMagic = true;
  File f = SD.open(STAGING_PATH, FILE_APPEND);
  if (!f) return;
  f.write(buf, len);
  f.close();
  upBytes += len;
  maybeDrawUploadOverlay();   // v1.5: keep the on-device display live mid-transfer
}

void finalizeUpload() {
  char bin[96], meta[96];
  snprintf(bin, sizeof(bin), "/CYD-Launcher/%s/app.bin", upFolder);
  snprintf(meta, sizeof(meta), "/CYD-Launcher/%s/meta.txt", upFolder);
  char dir[80];
  snprintf(dir, sizeof(dir), "/CYD-Launcher/%s", upFolder);
  if (!SD.exists(dir)) SD.mkdir(dir);
  if (SD.exists(bin)) SD.remove(bin);
  SD.rename(STAGING_PATH, bin);
  File mf = SD.open(meta, FILE_WRITE);
  if (mf) {
    char line[80];
    snprintf(line, sizeof(line), "name=%s\n", upName); mf.write((uint8_t *)line, strlen(line));
    // v1.12: an empty version writes NO version line at all -- so leaving
    // the Version field blank on the Replace form CLEARS the app's
    // version instead of keeping the old one.
    if (upVersion[0]) {
      snprintf(line, sizeof(line), "version=%s\n", upVersion); mf.write((uint8_t *)line, strlen(line));
    }
    mf.close();
  }
  setFailedFlag(upFolder, false);   // replaced app: clear failed flag
  sessionUploads++;
  upPendingConfirm = false;
  logEvent("%s %s", upIsReplace ? "updated" : "uploaded", upFolder);   // v1.15 (#20)
  scanApps();
}

// Returns true if this upload should pause for the older-version warning.
bool uploadLooksOlder() {
  char bin[96];
  snprintf(bin, sizeof(bin), "/CYD-Launcher/%s/app.bin", upFolder);
  if (!SD.exists(bin)) return false;
  if (upVersion[0] == 0) return false;
  for (int i = 0; i < appCount; i++)
    if (strcmp(apps[i].folder, upFolder) == 0)
      return apps[i].version[0] && strcmp(upVersion, apps[i].version) < 0;
  return false;
}

// Runs in the POST handler, when ALL form fields have been parsed. This is
// where name/version/folder are read (v1.2) -- at file-start time they did
// not exist yet because the Binary field comes first in the form.
void finishUploadPost() {
  // Resolve the target folder + display name + version.
  if (upIsReplace) {
    if (!upReplaceFolder[0]) {   // ?app= missing or not a known app
      if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
      String h; webPageHead(h, "Upload rejected");
      h += "<div class='card'><p class='err'>Unknown app to replace. Go back to the app list and use its Replace link.</p><p><a href='/'>Back</a></p></div>";
      webPageFoot(h);
      server.send(400, "text/html", h);
      return;
    }
    strncpy(upFolder, upReplaceFolder, sizeof(upFolder) - 1); upFolder[sizeof(upFolder) - 1] = 0;
    String ver = server.arg("version");
    strncpy(upVersion, ver.c_str(), sizeof(upVersion) - 1); upVersion[sizeof(upVersion) - 1] = 0;
    // v1.14 (#12): the Update page can rename in the same visit -- a
    // non-empty Name field wins; blank keeps the existing display name.
    String nm = server.arg("name");
    if (nm.length()) {
      strncpy(upName, nm.c_str(), sizeof(upName) - 1);
    } else {
      upName[0] = 0;
      for (int i = 0; i < appCount; i++)
        if (strcmp(apps[i].folder, upFolder) == 0) strncpy(upName, apps[i].name, sizeof(upName) - 1);
      if (!upName[0]) strncpy(upName, upFolder, sizeof(upName) - 1);
    }
    upName[sizeof(upName) - 1] = 0;
  } else {
    String name = server.arg("name");
    String ver = server.arg("version");
    String folder = server.arg("folder");
    if (folder.length() == 0) folder = name;
    char clean[40];
    deriveCleanFolder(folder.c_str(), clean, sizeof(clean));
    strncpy(upFolder, clean, sizeof(upFolder) - 1); upFolder[sizeof(upFolder) - 1] = 0;
    strncpy(upName, name.length() ? name.c_str() : clean, sizeof(upName) - 1); upName[sizeof(upName) - 1] = 0;
    strncpy(upVersion, ver.c_str(), sizeof(upVersion) - 1); upVersion[sizeof(upVersion) - 1] = 0;
  }
  if (!upFileSeen || upBadMagic || upBytes == 0) {
    if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
    String h; webPageHead(h, "Upload rejected");
    h += "<div class='card'><p class='err'>That file is not a valid ESP32 .bin (empty or bad first byte).</p><p><a href='/'>Back</a></p></div>";
    webPageFoot(h);
    server.send(400, "text/html", h);
    return;
  }
  if (uploadLooksOlder()) {   // feature 13: warn, wait for a second confirm
    upPendingConfirm = true;
    String h; webPageHead(h, "Version looks older");
    h += "<div class='card'><p class='warn'>You are replacing <b>"; h += upFolder;
    h += "</b> with version <b>"; h += upVersion;
    h += "</b>, which looks older than the version already on the card.</p>"
         "<form method='POST' action='/uploadconfirm'>"
         "<input type='hidden' name='pin'>"
         "<input class='danger' type='submit' value='Replace anyway'></form>"
         "<p><a href='/'>Cancel</a></p></div>";
    webPageFoot(h);
    server.send(200, "text/html", h);
    return;
  }
  finalizeUpload();
  sendBackToRoot();
}

void handleUploadFile() {
  HTTPUpload &u = server.upload();
  if (u.status == UPLOAD_FILE_START) beginStagedUpload(false);
  else if (u.status == UPLOAD_FILE_WRITE) writeStagedChunk(u.buf, u.currentSize, upBytes == 0);
  else if (u.status == UPLOAD_FILE_END) { upActive = false; needRedraw = true; }
  else if (u.status == UPLOAD_FILE_ABORTED) { upActive = false; needRedraw = true; /* staging left; deleted at next upload / boot */ }
}

void sendAbortedPage() {
  if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
  String h; webPageHead(h, "Upload aborted");
  h += "<div class='card'><p class='err'>Upload aborted on the CYD -- nothing was installed.</p><p><a href='/'>Back</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

// v1.15 (#14): the picked file was not <Sketch>.ino.bin.
void sendBadNamePage() {
  if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
  String h; webPageHead(h, "Upload rejected");
  h += "<div class='card'><p class='err'>That file is not an exported app binary -- nothing was installed.</p>"
       "<p>In the Arduino IDE use Sketch &gt; Export Compiled Binary, then upload the file named "
       "&lt;Sketch&gt;.ino.bin (not the bootloader, partitions or merged .bin).</p>"
       "<p><a href='/'>Back</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

void handleUploadPost() {
  if (upAborted) { sendAbortedPage(); return; }   // v1.14 (#13)
  if (upBadName) { sendBadNamePage(); return; }   // v1.15 (#14)
  if (!pinOk()) { sendPinError(); return; }
  finishUploadPost();
  upFileSeen = false;
}

// v1.14 (#12): the per-app UPDATE page -- name, version and .bin all
// changeable in one visit. The name/version-only form posts to /rename
// (meta.txt rewrite, no file needed); the .bin form keeps the v1.13
// field order (hidden PIN + size BEFORE the file field) and its folder
// in the POST URL, and its Name field now renames too (blank = keep).
// Both version fields come prefilled; blanking one clears the version.
void handleReplaceForm() {
  String folder = server.arg("app");
  int idx = -1;
  for (int i = 0; i < appCount; i++)
    if (folder == apps[i].folder) idx = i;
  String h; webPageHead(h, "Update app");
  if (idx < 0) {
    h += "<div class='card'><p class='err'>Unknown app. Go back to the app list and use its Update link.</p><p><a href='/'>Back</a></p></div>";
    webPageFoot(h);
    server.send(400, "text/html", h);
    return;
  }
  h += "<div class='card'><h3>Update "; h += apps[idx].name; h += "</h3>";
  h += "<p>Folder: <b>"; h += folder; h += "</b></p>";
  h += "<form method='POST' action='/rename'>"
       "<input type='hidden' name='folder' value='"; h += folder; h += "'>"
       "<label>Display name</label><input name='name' value='"; h += apps[idx].name; h += "'>"
       "<label>Version (blank clears it)</label><input name='version' value='"; h += apps[idx].version; h += "'>"
       "<input type='hidden' name='pin'>"
       "<input type='submit' value='Save name &amp; version'></form></div>";
  h += "<div class='card'><h3>Replace the .bin</h3>"
       "<form class='upload-form' method='POST' action='/replace?app="; h += folder;
  h += "' enctype='multipart/form-data'>"
       "<input type='hidden' name='pin'>"
       "<input type='hidden' name='fsize'>"
       "<label>Binary (.ino.bin)</label><input type='file' name='file'>"
       "<label>Display name</label><input name='name' value='"; h += apps[idx].name; h += "'>"
       "<label>Version (blank clears it)</label><input name='version' value='"; h += apps[idx].version; h += "'>"
       "<div class='upstat'></div>"
       "<input type='submit' value='Replace .bin'></form>"
       "<p><a href='/'>Back</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

void handleReplaceFile() {
  HTTPUpload &u = server.upload();
  if (u.status == UPLOAD_FILE_START) beginStagedUpload(true);
  else if (u.status == UPLOAD_FILE_WRITE) writeStagedChunk(u.buf, u.currentSize, upBytes == 0);
  else if (u.status == UPLOAD_FILE_END) { upActive = false; needRedraw = true; }
  else if (u.status == UPLOAD_FILE_ABORTED) { upActive = false; needRedraw = true; }
}

void handleReplacePost() {
  if (upAborted) { sendAbortedPage(); return; }   // v1.14 (#13)
  if (upBadName) { sendBadNamePage(); return; }   // v1.15 (#14)
  if (!pinOk()) { sendPinError(); return; }
  finishUploadPost();   // resolves folder/name/version (name kept from the existing app)
  upFileSeen = false;
}

void handleUploadConfirm() {
  if (!pinOk()) { sendPinError(); return; }
  if (upPendingConfirm) finalizeUpload();
  sendBackToRoot();
}

void handleDeleteGet() {
  String folder = server.arg("app");
  String h; webPageHead(h, "Delete app?");
  h += "<div class='card'><p>Delete <b>"; h += folder;
  h += "</b> from the SD card? This cannot be undone.</p>"
       "<form method='POST' action='/delete'>";
  h += "<input type='hidden' name='app' value='"; h += folder; h += "'>"
       "<input type='hidden' name='pin'>"
       "<input class='danger' type='submit' value='Delete it'></form>"
       "<p><a href='/'>Cancel</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

void handleDeletePost() {
  if (!pinOk()) { sendPinError(); return; }
  String folder = server.arg("app");
  char p[96];
  snprintf(p, sizeof(p), "/CYD-Launcher/%s/app.bin", folder.c_str()); SD.remove(p);
  snprintf(p, sizeof(p), "/CYD-Launcher/%s/meta.txt", folder.c_str()); SD.remove(p);
  snprintf(p, sizeof(p), "/CYD-Launcher/%s/~upload.tmp", folder.c_str()); SD.remove(p);
  snprintf(p, sizeof(p), "/CYD-Launcher/%s", folder.c_str()); SD.rmdir(p);
  scanApps();
  sendBackToRoot();
}

void handleRename() {
  if (!pinOk()) { sendPinError(); return; }
  String folder = server.arg("folder");
  char meta[96];
  snprintf(meta, sizeof(meta), "/CYD-Launcher/%s/meta.txt", folder.c_str());
  File mf = SD.open(meta, FILE_WRITE);
  if (mf) {
    char line[96];
    snprintf(line, sizeof(line), "name=%s\n", server.arg("name").c_str()); mf.write((uint8_t *)line, strlen(line));
    snprintf(line, sizeof(line), "version=%s\n", server.arg("version").c_str()); mf.write((uint8_t *)line, strlen(line));
    mf.close();
  }
  scanApps();
  sendBackToRoot();
}

void handleOrder() {
  if (!pinOk()) { sendPinError(); return; }
  String order = server.arg("order");
  File f = SD.open("/CYD-Launcher/order.txt", FILE_WRITE);
  if (f) { f.write((uint8_t *)order.c_str(), order.length()); f.close(); }
  scanApps();
  sendBackToRoot();
}

// ---- Return snippet reference (v1.3) ---------------------------------------
// The exact snippet + instructions, served by the launcher itself so it is
// always at hand when adding a new app. Plain-text twin at /snippet.txt.
static const char *SNIPPET_TXT =
  "// ==== CYD-Launcher return snippet =====================================\n"
  "// What this does: this app was launched by CYD-Launcher, which lives\n"
  "// in the OTHER OTA slot. The code in setup() below points the NEXT\n"
  "// boot back at the Launcher's slot, so a reset or power cycle returns\n"
  "// to the Launcher menu instead of booting this app again. This boot\n"
  "// keeps running this app completely normally -- nothing else changes.\n"
  "// The 0xE9 check makes the snippet a no-op when the other slot is\n"
  "// empty (e.g. this app was flashed by USB on its own), so it is safe\n"
  "// to leave in permanently. Do NOT combine it with this app's own OTA\n"
  "// update feature -- that writes into the Launcher's slot.\n"
  "//\n"
  "// 1) With the other #include lines at the top of the sketch:\n"
  "#include <esp_ota_ops.h>   // ESP32 OTA partition API (built into the core)\n"
  "\n"
  "// 2) As the VERY FIRST thing inside setup(), before anything else:\n"
  "  const esp_partition_t *run  = esp_ota_get_running_partition();       // the slot THIS app is running from\n"
  "  const esp_partition_t *prev = esp_ota_get_next_update_partition(run); // the other slot -- where the Launcher lives\n"
  "  if (prev) {\n"
  "    uint8_t magic = 0;\n"
  "    esp_partition_read(prev, 0, &magic, 1);   // read the first byte of the image in the other slot\n"
  "    if (magic == 0xE9)                        // 0xE9 = a real ESP32 app image is there (the Launcher)\n"
  "      esp_ota_set_boot_partition(prev);       // boot the Launcher on the next reset / power cycle\n"
  "  }\n";

void handleSnippetText() {
  server.send(200, "text/plain", SNIPPET_TXT);
}

void handleSnippet() {
  String h; webPageHead(h, "Return snippet for new apps");
  h += "<div class='card'><h3>Return snippet — paste this into every app</h3>"
       "<p>So a power cycle or reset comes back to the Launcher, the app has "
       "to hand the boot slot back. Paste two things into the app's sketch:</p>"
       "<p><b>1.</b> With the other <b>#include</b> lines at the top of the sketch:</p>"
       "<pre>// CYD-Launcher return snippet (part 1 of 2): the OTA partition\n"
       "// API this app uses in setup() to hand the boot slot back to\n"
       "// the Launcher. Built into the ESP32 core -- no library to install.\n"
       "#include &lt;esp_ota_ops.h&gt;</pre>"
       "<p><b>2.</b> As the <b>very first thing</b> inside <b>setup()</b> — before "
       "anything else runs:</p>"
       "<pre>// CYD-Launcher return snippet (part 2 of 2): this app was launched\n"
       "// by CYD-Launcher, which lives in the OTHER OTA slot. Point the\n"
       "// NEXT boot back at the Launcher, so a reset / power cycle\n"
       "// returns to the Launcher menu. This boot runs this app normally.\n"
       "const esp_partition_t *run  = esp_ota_get_running_partition();       // slot THIS app runs from\n"
       "const esp_partition_t *prev = esp_ota_get_next_update_partition(run); // other slot = the Launcher\n"
       "if (prev) {\n"
       "  uint8_t magic = 0;\n"
       "  esp_partition_read(prev, 0, &amp;magic, 1); // first byte of the other slot's image\n"
       "  if (magic == 0xE9)                        // 0xE9 = a real app image is there\n"
       "    esp_ota_set_boot_partition(prev);       // boot the Launcher next time\n"
       "}</pre>"
       "<p><b>How it works:</b> with two OTA slots, the app's \"next update "
       "partition\" is the Launcher's slot. The snippet points the <i>next</i> "
       "boot back at it and the app then runs normally for this boot. The "
       "0xE9 check makes it a no-op when the other slot is empty — e.g. the "
       "app was flashed by USB on its own — so it is safe to leave in.</p>"
       "<p class='warn'><b>Rules:</b></p>"
       "<p>1. Only paste it into apps you run through this Launcher.<br>"
       "2. Build the app with the <b>Minimal SPIFFS (1.9MB APP with OTA)</b> "
       "partition scheme and export its .bin (Sketch &gt; Export Compiled Binary).<br>"
       "3. Do NOT use the app's own OTA update while it runs under the "
       "Launcher — its OTA writes into the Launcher's slot and overwrites "
       "the Launcher. Update apps through this page (Update) instead.<br>"
       "4. Without the Launcher installed, the snippet does nothing — "
       "unless the other slot holds an old self-OTA'd copy of the app, in "
       "which case boots can alternate between versions. Snippet + the "
       "app's own OTA do not mix.</p>"
       "<p>Plain-text version (easier to copy): <a href='/snippet.txt'>/snippet.txt</a></p>"
       "<p><a href='/'>Back to app list</a></p></div>";
  webPageFoot(h);
  server.send(200, "text/html", h);
}

// v1.10: web side of the hold-to-launch setting. Only preset values are
// accepted; 0 means a plain tap launches.
void handleHoldSetting() {
  if (!pinOk()) { sendPinError(); return; }
  int v = server.arg("holdms").toInt();
  bool ok = false;
  for (unsigned int i = 0; i < sizeof(HOLD_PRESETS) / sizeof(HOLD_PRESETS[0]); i++)
    if (HOLD_PRESETS[i] == v) ok = true;
  if (!ok) {
    String h; webPageHead(h, "Invalid hold time");
    h += "<div class='card'><p class='err'>That hold time is not one of the presets.</p>"
         "<p><a href='/'>Back</a></p></div>";
    webPageFoot(h);
    server.send(400, "text/html", h);
    return;
  }
  holdMs = v;
  saveSettings();
  needRedraw = true;
  sendBackToRoot();
}

void setupServer() {
  const char *hdrs[] = {"Cookie"};
  server.collectHeaders(hdrs, 1);   // needed for the lpin cookie (feature 9)
  server.on("/", HTTP_GET, handleRoot);
  server.on("/snippet", HTTP_GET, handleSnippet);
  server.on("/snippet.txt", HTTP_GET, handleSnippetText);
  server.on("/setpin", HTTP_POST, handleSetPin);
  server.on("/upload", HTTP_POST, handleUploadPost, handleUploadFile);
  server.on("/replaceform", HTTP_GET, handleReplaceForm);
  server.on("/replace", HTTP_POST, handleReplacePost, handleReplaceFile);
  server.on("/uploadconfirm", HTTP_POST, handleUploadConfirm);
  server.on("/download", HTTP_GET, handleDownload);
  server.on("/delete", HTTP_GET, handleDeleteGet);
  server.on("/delete", HTTP_POST, handleDeletePost);
  server.on("/rename", HTTP_POST, handleRename);
  server.on("/order", HTTP_POST, handleOrder);
  server.on("/checkall", HTTP_GET, handleCheckAll);
  server.on("/log", HTTP_GET, handleLog);
  server.on("/renamedevice", HTTP_POST, handleRenameDevice);
  server.on("/holdsetting", HTTP_POST, handleHoldSetting);
  // (No /selfupdate route -- v1.11: the Launcher updates over USB only.)
}

// ============================================================================
//  Touch handling per screen
// ============================================================================
int rowSlotAt(int y) {
  if (y < HEADER_H || y >= SCR_H - FOOTER_H) return -1;
  return (y - HEADER_H) / ROW_H;
}
bool footerPrevAt(int x, int y) { return y >= SCR_H - FOOTER_H && x < SCR_W / 3; }
bool footerNextAt(int x, int y) { return y >= SCR_H - FOOTER_H && x >= SCR_W * 2 / 3; }

void handleMenuTap(int x, int y) {
  if (footerPrevAt(x, y)) { if (menuPage > 0) menuPage--; needRedraw = true; return; }
  if (footerNextAt(x, y)) { if (menuPage < menuPages() - 1) menuPage++; needRedraw = true; return; }
  int slot = rowSlotAt(y);
  if (slot < 0) return;
  int idx = menuPage * rowsPerPage() + slot;
  if (idx >= menuRowCount()) return;
  if (appCount > 0 && idx < appCount) { launchApp(idx); return; }
  int sys = idx - (appCount > 0 ? appCount : 1);
  if (appCount == 0 && idx == 0) return;   // "No apps yet" is not tappable
  if (sys == 0) {   // Upload App
    if (!wifiConnected) {
      startWifiScan();   // async: runs behind the message; its OK tap lands on the list/searching screen
      showMessage("Connect WiFi first", "Uploads happen over your home WiFi. OK goes to the network list; Top goes back to the front page.", SCR_WIFI_LIST);
      return;
    }
    sessionUploads = 0;   // PIN is per-boot since v1.6 -- not regenerated here
    screenState = SCR_UPLOAD_INFO;
    needRedraw = true;
  } else if (sys == 1) {   // Options (WiFi Setup lives inside it since v1.7)
    optionsPage = 0;
    screenState = SCR_SYSTEM;
    needRedraw = true;
  }
}

void handleWifiListTap(int x, int y) {
  if (y < HEADER_H && x < 80) { screenState = SCR_MENU; needRedraw = true; return; }
  // Footer zones use the SAME WIFI_FT_* constants as drawWifiFooter().
  if (y >= SCR_H - FOOTER_H) {
    if (x < WIFI_FT_BACK_W) { screenState = SCR_MENU; needRedraw = true; return; }
    if (x >= WIFI_FT_PREV_X && x < WIFI_FT_NEXT_X) { if (wifiListPage > 0) wifiListPage--; needRedraw = true; return; }
    if (x >= WIFI_FT_NEXT_X) { if (wifiListPage < wifiPages() - 1) wifiListPage++; needRedraw = true; return; }
    return;   // dots zone: no action
  }
  int slot = rowSlotAt(y);
  if (slot < 0) return;
  int idx = wifiListPage * rowsPerPage() + slot;
  if (idx >= wifiRowCount()) return;
  if (idx == scanCount) { startWifiScan(); return; }   // Rescan row
  const char *ssid = scanSsid[idx];
  if (scanEnc[idx] == WIFI_AUTH_OPEN) {
    tft.fillScreen(COL_BG);   // v1.1: was drawing over the list rows
    drawHeader("Joining...");
    char jmsg[48];
    snprintf(jmsg, sizeof(jmsg), "Joining %s", ssid);
    printCenteredFit(120, jmsg, COL_TEXT, COL_BG);
    if (tryConnect(ssid, "", 12000)) {
      wifiConnected = true;
      saveWifiCred(ssid, "");
      startServices();
      screenState = SCR_MENU;
    } else {
      showMessage("WiFi failed", "Could not join that network.", SCR_WIFI_LIST);
      return;
    }
    needRedraw = true;
    return;
  }
  strncpy(passSsid, ssid, sizeof(passSsid) - 1); passSsid[sizeof(passSsid) - 1] = 0;
  passBuf[0] = 0; passShow = false; kbShift = false; kbSymbols = false;
  kbForName = false;   // v1.15 (#21): this entry is a password, not the device name
  screenState = SCR_WIFI_PASS;
  needRedraw = true;
}

// Hit-test uses the SAME unit grid as drawKbRow (kbRowKeys + kbUnitX), so
// a tap always lands on the key that is drawn there.
void kbHitTest(int x, int y) {
  if (!kbForName && y >= 56 && y < kbFieldY() && x > SCR_W - 76) { passShow = !passShow; needRedraw = true; return; }  // Show/Hide
  // Top chip in the Network row: zone matches KB_BACK_* as drawn, with a
  // couple of px of slack. v1.7: goes straight to the TOP page (front
  // page), abandoning the password entry -- no scan is running at this
  // point, so nothing else needs cancelling. Checked before the header
  // tap below. (v1.15 #21: from the name entry it returns to Options.)
  if (x < KB_BACK_X + KB_BACK_W + 4 && y >= kbBackY() - 2 && y < kbBackY() + kbBackH() + 2) {
    if (kbForName) { kbForName = false; screenState = SCR_SYSTEM; }
    else screenState = SCR_MENU;
    needRedraw = true; return;
  }
  if (y < HEADER_H && x < 110) {
    if (kbForName) { kbForName = false; screenState = SCR_SYSTEM; }
    else screenState = SCR_MENU;
    needRedraw = true; return;
  }               // Top (header)
  if (y >= kbSaveY() && y < kbSaveY() + kbSaveH()) {   // Save & Join / Save name
    if (kbForName) {
      // v1.15 (#21): sanitize like the web rename (no <>& or quotes,
      // printable ASCII, trimmed, max 24 chars), then store exactly
      // like handleRenameDevice does.
      char clean[25]; int o = 0;
      for (int i = 0; passBuf[i] && o < 24; i++) {
        char c = passBuf[i];
        if (c < 32 || c > 126 || c == '<' || c == '>' || c == '&' || c == '\'' || c == '"') continue;
        clean[o++] = c;
      }
      clean[o] = 0;
      while (o > 0 && clean[o - 1] == ' ') clean[--o] = 0;
      int st = 0; while (clean[st] == ' ') st++;
      kbForName = false;
      if (clean[st]) {
        strncpy(deviceName, clean + st, sizeof(deviceName) - 1);
        deviceName[sizeof(deviceName) - 1] = 0;
        deriveMdnsHost();
        prefs.begin("launcher", false);
        prefs.putString("devName", deviceName);
        prefs.end();
        exportSettings();   // v1.15 (#17): keep the SD copy in step
        char body[200];
        snprintf(body, sizeof(body),
                 "Name saved -- the title uses it now. The web address %s.local applies after a restart.",
                 mdnsHost);
        showMessage("Device Name", body, SCR_SYSTEM);
      } else {
        showMessage("Device Name", "The name was empty -- nothing changed.", SCR_SYSTEM);
      }
      return;
    }
    tft.fillScreen(COL_BG);
    drawHeader("Joining...");
    char jmsg[48];
    snprintf(jmsg, sizeof(jmsg), "Joining %s", passSsid);
    printCenteredFit(120, jmsg, COL_TEXT, COL_BG);
    if (tryConnect(passSsid, passBuf, 12000)) {
      wifiConnected = true;
      saveWifiCred(passSsid, passBuf);   // saved ONLY after a successful join
      startServices();
      screenState = SCR_MENU;
      needRedraw = true;
    } else {
      showMessage("Failed - try again", "That password did not join. Nothing was saved.", SCR_WIFI_PASS);
    }
    return;
  }
  if (y < kbTop() || y >= kbTop() + 4 * kbRowH()) return;
  int row = (y - kbTop()) / kbRowH();
  KbKey keys[12];
  int n = kbRowKeys(row, keys);
  int len = strlen(passBuf);
  for (int i = 0; i < n; i++) {
    if (x < kbUnitX(keys[i].u) || x >= kbUnitX(keys[i].u + keys[i].span)) continue;
    switch (keys[i].action) {
      case KBA_SHIFT: kbShift = !kbShift; break;
      case KBA_BACK:  if (len > 0) passBuf[len - 1] = 0; break;
      case KBA_MODE:  kbSymbols = !kbSymbols; break;
      case KBA_CLEAR: passBuf[0] = 0; break;
      case KBA_SPACE: if (len < 63) { passBuf[len] = ' '; passBuf[len + 1] = 0; } break;
      default: {   // KBA_CHAR
        char c = keys[i].ch;
        if (!kbSymbols && kbShift && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (len < 63) { passBuf[len] = c; passBuf[len + 1] = 0; }
        break;
      }
    }
    needRedraw = true;
    return;
  }
}

// v1.14 (#10): rotation pick screen -- four rows, current marked.
void drawRotation() {
  tft.fillScreen(COL_BG);
  drawHeader("Rotation");
  static const char *names[4] = {"Portrait (0 deg)", "Landscape (90 deg)",
                                 "Portrait flip (180 deg)", "Landscape flip (270 deg)"};
  for (int i = 0; i < 4; i++)
    drawTextRow(i, names[i], i == uiRotation ? "current" : "");
  tft.fillRect(0, SCR_H - FOOTER_H, SCR_W, FOOTER_H, COL_HDR);
  tft.drawLine(0, SCR_H - FOOTER_H, SCR_W, SCR_H - FOOTER_H, COL_SEP);
  tft.setTextFont(2);
  tft.setTextColor(COL_TEXT, COL_HDR);
  tft.setCursor(10, SCR_H - FOOTER_H + 10); tft.print("< Top");
}

// Apply a candidate rotation WITHOUT saving it: the confirm screen
// (drawn in the new rotation) must be tapped within 15 s, else loop()
// reverts. A rotation used for the first time has no calibration yet,
// so calibrate it first -- that saves under the new rotation's keys.
void startRotationPreview(int r) {
  prevRot = uiRotation;
  pendingRot = r;
  uiRotation = r;
  applyRotation();
  menuPage = 0; optionsPage = 0; wifiListPage = 0;
  loadCalFor(r);
  if (!calValid) runCalibration();
  rotConfirmUntil = millis() + 15000;
  screenState = SCR_ROT_CONFIRM;
  needRedraw = true;
}

void commitRotation() {
  pendingRot = -1;
  saveSettings();   // persists "rot" with the now-current uiRotation
  screenState = SCR_SYSTEM;
  needRedraw = true;
}

void revertRotation() {
  uiRotation = prevRot;
  applyRotation();
  loadCalFor(uiRotation);
  pendingRot = -1;
  screenState = SCR_SYSTEM;
  needRedraw = true;
}

void drawRotConfirm() {
  tft.fillScreen(COL_BG);
  printCentered(SCR_H * 20 / 100, "New rotation", 4, COL_TEXT, COL_BG);
  printCentered(SCR_H * 38 / 100, "If this reads the right way up,", 2, COL_DIM, COL_BG);
  printCentered(SCR_H * 45 / 100, "tap the button to keep it.", 2, COL_DIM, COL_BG);
  int by = SCR_H * 58 / 100;
  tft.fillRoundRect(40, by, SCR_W - 80, 48, 6, COL_OK);
  printCentered(by + 11, "Keep this rotation", 4, COL_TEXT, COL_OK);
  long secs = (long)(rotConfirmUntil - millis() + 999) / 1000;
  if (secs < 0) secs = 0;
  char b[40]; snprintf(b, sizeof(b), "Reverts in %ld s", secs);
  printCentered(SCR_H * 82 / 100, b, 2, COL_DIM, COL_BG);
}

void handleRotationTap(int x, int y) {
  if (y >= SCR_H - FOOTER_H) { screenState = SCR_SYSTEM; needRedraw = true; return; }
  int slot = rowSlotAt(y);
  if (slot < 0 || slot > 3) return;
  if (slot == uiRotation) { screenState = SCR_SYSTEM; needRedraw = true; return; }
  startRotationPreview(slot);
}

void handleRotConfirmTap(int x, int y) {
  int by = SCR_H * 58 / 100;
  if (x >= 40 && x < SCR_W - 40 && y >= by && y < by + 48) commitRotation();
}

void handleSystemTap(int x, int y) {
  // Footer Prev/Next first (same generic zones as the menu footer).
  if (footerPrevAt(x, y)) { if (optionsPage > 0) optionsPage--; needRedraw = true; return; }
  if (footerNextAt(x, y)) { if (optionsPage < optionsPages() - 1) optionsPage++; needRedraw = true; return; }
  int slot = rowSlotAt(y);
  if (slot < 0) return;
  int idx = optionsPage * rowsPerPage() + slot;
  if (idx >= optionsRowCount()) return;
  switch (idx) {
    case 0:   // Brightness
      brightnessPct = brightnessPct == 100 ? 70 : (brightnessPct == 70 ? 40 : 100);
      saveSettings(); applyBacklight(); needRedraw = true;
      break;
    case 1:   // WiFi Setup (moved here from the main menu in v1.7)
      startWifiScan();   // shows SCR_SEARCHING, then the list when done
      break;
    case 2:   // Calibrate Touch
      runCalibration();
      screenState = SCR_SYSTEM; needRedraw = true;
      break;
    case 3:   // Rescan SD
      if (!mountSd()) { screenState = SCR_NO_SD; }
      else { scanApps(); screenState = SCR_SYSTEM; }
      needRedraw = true;
      break;
    case 4:   // Sort: toggle Name <-> Recent, save, rescan (menu re-sorts)
      sortMode = sortMode == 1 ? 0 : 1;
      saveSettings();
      scanApps();
      needRedraw = true;
      break;
    case 5: {   // Hold to launch: cycle the presets (0 = plain tap)
      int n = sizeof(HOLD_PRESETS) / sizeof(HOLD_PRESETS[0]);
      int cur = 0;
      for (int i = 0; i < n; i++) if (HOLD_PRESETS[i] == holdMs) cur = i;
      holdMs = HOLD_PRESETS[(cur + 1) % n];
      saveSettings();
      needRedraw = true;
      break;
    }
    case 6:   // LED flash on upload (v1.14 #11): opt-in slow flash
      ledFlash = !ledFlash;
      saveSettings();
      if (!ledFlash) ledAllOff();
      needRedraw = true;
      break;
    case 7:   // Rotation (v1.14 #10): pick screen
      screenState = SCR_ROTATION; needRedraw = true;
      break;
    case 8:   // Device Name (v1.15 #21): rename right here, on the keyboard
      kbForName = true;
      strncpy(passBuf, deviceName, sizeof(passBuf) - 1);
      passBuf[sizeof(passBuf) - 1] = 0;
      passShow = true; kbShift = false; kbSymbols = false;
      screenState = SCR_WIFI_PASS; needRedraw = true;
      break;
    case 9:   // Wi-Fi Repair (v1.15 #16): confirm screen first
      screenState = SCR_REPAIR_CONFIRM; needRedraw = true;
      break;
    case 10:   // version row: inert
      break;
    case 11:   // < Top
      screenState = SCR_MENU; needRedraw = true;
      break;
  }
}

void handleTouch(int x, int y) {
  switch (screenState) {
    case SCR_MENU: handleMenuTap(x, y); break;
    case SCR_SEARCHING:
      // Only Top is live while scanning: cancel the scan, go to the menu.
      // Uses the same footer band + WIFI_FT_BACK_W zone as the list footer.
      if (y >= SCR_H - FOOTER_H && x < WIFI_FT_BACK_W) {
        WiFi.scanDelete();
        scanInProgress = false;
        screenState = SCR_MENU;
        needRedraw = true;
      }
      break;
    case SCR_WIFI_LIST: handleWifiListTap(x, y); break;
    case SCR_WIFI_PASS: kbHitTest(x, y); break;
    case SCR_SYSTEM: handleSystemTap(x, y); break;
    case SCR_ROTATION: handleRotationTap(x, y); break;
    case SCR_ROT_CONFIRM: handleRotConfirmTap(x, y); break;
    case SCR_REPAIR_CONFIRM: handleRepairTap(x, y); break;
    case SCR_UPLOAD_INFO:
      // v1.6: leaving this page no longer clears the PIN (it is per-boot
      // and shown on the front page).
      if (y >= SCR_H - FOOTER_H) { screenState = SCR_MENU; needRedraw = true; }
      break;
    case SCR_MESSAGE:
      if (y >= SCR_H - FOOTER_H) {
        // v1.7 two zones: left "< Top" ALWAYS goes to the front page.
        // Right "OK >" (drawn only when msgReturn != SCR_MENU) goes to
        // msgReturn -- and only there does the land-on-SEARCHING rule
        // apply: if the return target is the WiFi list but its scan is
        // still running (the "Connect WiFi first" path), land on the
        // searching screen instead; finishScan() swaps in the list.
        if (msgReturn != SCR_MENU && x >= MSG_FT_TOP_W)
          screenState = (msgReturn == SCR_WIFI_LIST && scanInProgress) ? SCR_SEARCHING : msgReturn;
        else
          screenState = SCR_MENU;
        needRedraw = true;
      }
      break;
    case SCR_NO_SD:
      if (y >= noSdBtnY && y < noSdBtnY + 44) {
        if (mountSd()) { scanApps(); screenState = SCR_MENU; }
        needRedraw = true;
      } else if (y >= noSdTopY && y < noSdTopY + 44) {
        // v1.7: Top page works even with no SD -- the menu then shows
        // "No apps yet" + the system rows, and Options > Rescan SD can
        // retry the card from there.
        screenState = SCR_MENU;
        needRedraw = true;
      }
      break;
    default: break;
  }
}

// Feature 2 (v1.12): judge the PREVIOUS app's run, once per boot. A launch
// recorded expectRet + the launch epoch (see launchApp). If the launcher
// is back within ~2 minutes of that launch, the app almost certainly
// bounced (crashed or never really ran): count a quick return, and 3 in a
// row for the same app set its "! failed" flag. If it was away longer,
// the app genuinely ran: clear the count, and clear a stale failed flag
// too -- a healthy long run rehabilitates the app. When either timestamp
// is unusable (clock never synced), nothing is counted either way.
void evaluateReturn() {
  prefs.begin("launcher", false);
  if (!prefs.getInt("expectRet", 0)) { prefs.end(); return; }
  String lastApp = prefs.getString("lastApp", "");
  int launchEpoch = prefs.getInt("launchEpoch", 0);
  prefs.putInt("expectRet", 0);
  // NTP may need a moment after the WiFi join; give it up to ~4 s, but
  // only when there is a timestamp worth comparing against.
  if (launchEpoch > 0 && wifiConnected) {
    for (int i = 0; i < 20 && time(nullptr) < 1700000000; i++) delay(200);
  }
  time_t now = time(nullptr);
  if (launchEpoch > 0 && now > 1700000000 && lastApp.length()) {
    long gap = (long)now - (long)launchEpoch;
    String streakApp = prefs.getString("streakApp", "");
    int streak = prefs.getInt("streak", 0);
    if (gap > 120) {                       // long run: healthy
      if (streakApp == lastApp) { prefs.putInt("streak", 0); }
      prefs.end();
      setFailedFlag(lastApp.c_str(), false);
      logEvent("return %s healthy (%lds)", lastApp.c_str(), gap);   // v1.15 (#20)
      return;
    }
    // Quick return: count it against this app.
    streak = (streakApp == lastApp) ? streak + 1 : 1;
    prefs.putString("streakApp", lastApp);
    prefs.putInt("streak", streak);
    prefs.end();
    logEvent("return %s quick (%lds) streak %d", lastApp.c_str(), gap, streak);   // v1.15 (#20)
    if (streak >= 3) {
      setFailedFlag(lastApp.c_str(), true);
      logEvent("marked %s ! failed (3 quick returns)", lastApp.c_str());   // v1.15 (#20)
    }
    return;
  }
  prefs.end();
}

// ============================================================================
//  setup / loop
// ============================================================================
void setup() {
  Serial.begin(115200);
  // v1.14 (#11): hold the on-board RGB LED off from the first moment --
  // before this the pins were never configured and it glowed unmanaged.
  pinMode(LED_R_PIN, OUTPUT);
  pinMode(LED_G_PIN, OUTPUT);
  pinMode(LED_B_PIN, OUTPUT);
  ledAllOff();
  // v1.6: the web PIN is per-boot -- generated once here, shown in small
  // text in the front page's top banner (and big on the Upload page),
  // valid for web POSTs for the whole session.
  snprintf(sessionPin, sizeof(sessionPin), "%04u", (unsigned)(esp_random() % 10000));
  // If this image was booted as a pending-verify OTA image, mark the
  // LAUNCHER valid so rollback keeps returning here. (Launched apps never
  // do this, which is exactly what makes restart return to the launcher.)
  {
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY)
      esp_ota_mark_app_valid_cancel_rollback();
  }
  pinMode(TOUCH_CLK_PIN, OUTPUT);
  pinMode(TOUCH_MOSI_PIN, OUTPUT);
  pinMode(TOUCH_CS_PIN, OUTPUT);
  pinMode(TOUCH_MISO_PIN, INPUT);
  pinMode(TOUCH_IRQ_PIN, INPUT);
  digitalWrite(TOUCH_CS_PIN, HIGH);
  digitalWrite(TOUCH_CLK_PIN, LOW);
  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);

  loadSettings();
  // (Pre-v1.12 there was an unconditional expectRet clear here. It
  // defeated evaluateReturn() entirely -- the flag was always gone
  // before the verdict ran, so quick returns were never counted.
  // Removed in v1.15; evaluateReturn consumes the flag itself.)

  tft.init();
  tft.invertDisplay(false);   // mandatory on his panel (photo negative otherwise)
  applyRotation();            // v1.14: the saved rotation (was fixed portrait)
  tft.fillScreen(COL_BG);
  ledcSetup(0, 5000, 8);
  ledcAttachPin(BACKLIGHT_PIN, 0);
  applyBacklight();

  // Splash + BOOT-button calibration window. GPIO0 is a strapping pin:
  // holding BOOT at the exact power-on instant enters download mode, so we
  // do NOT sample at reset. The user presses BOOT just AFTER powering on,
  // while this splash is up; holding it >= 1500 ms of the 2500 ms window
  // runs calibration.
  printCenteredFit(SCR_H * 31 / 100, deviceName, COL_TEXT, COL_BG);   // v1.7: fitted (custom names can be long)
  printCentered(SCR_H * 44 / 100, "Hold BOOT now = calibrate", 2, COL_DIM, COL_BG);
  printCentered(SCR_H / 2, "v" FW_VERSION, 2, COL_DIM, COL_BG);
  bool wantCal = false;
  {
    unsigned long winStart = millis();
    unsigned long pressStart = 0;
    while (millis() - winStart < 2500) {
      if (digitalRead(BOOT_BTN_PIN) == LOW) {
        if (pressStart == 0) pressStart = millis();
        if (millis() - pressStart >= 1500) { wantCal = true; break; }
      } else pressStart = 0;
      delay(10);
    }
  }
  if (wantCal || !calValid) runCalibration();

  if (!mountSd()) {
    screenState = SCR_NO_SD;
  } else {
    scanApps();
    logEvent("boot v%s", FW_VERSION);   // v1.15 (#20)
    // v1.15 (#17): SD-first settings -- an existing settings.txt wins
    // over NVS (import, then reload the in-RAM values from it); with
    // no file yet, export the current NVS settings as the migration.
    if (importSettingsFromSd()) {
      int oldRot = uiRotation;
      loadSettings();
      applyBacklight();
      if (uiRotation != oldRot) { applyRotation(); loadCalFor(uiRotation); }
      if (!calValid) runCalibration();   // imported rotation never calibrated here
      scanApps();   // imported failed flags / last-launch values
    } else {
      exportSettings();
    }
    // v1.2: clear a staging file left behind by an abandoned web upload.
    // (It sits at the /CYD-Launcher/ root, so scanApps never listed it.)
    if (SD.exists(STAGING_PATH)) SD.remove(STAGING_PATH);
    screenState = SCR_MENU;
  }
  loadWifiCreds();
  if (wifiCount > 0) {
    tft.fillScreen(COL_BG);
    drawHeader(deviceName);   // screenState is SCR_MENU here: small fitted title + PIN ladder
    tft.setTextFont(2); tft.setTextColor(COL_DIM, COL_BG);
    tft.setCursor(10, SCR_H * 37 / 100); tft.print("Connecting WiFi...");
    connectSavedWifi();
  }
  evaluateReturn();   // v1.12: judge the previous app's run (feature 2)
  checkBootNext();    // v1.14: a sister app asked to boot straight into a sibling
  lastTouchMs = millis();
  needRedraw = true;
}

void loop() {
  if (serverStarted) server.handleClient();
  ledService();   // v1.14 (#11): LED off, or flashing with an upload
  // v1.14 (#10): rotation confirm -- revert when the window lapses;
  // repaint twice a second so the countdown stays live.
  if (screenState == SCR_ROT_CONFIRM && pendingRot >= 0) {
    if ((long)(millis() - rotConfirmUntil) >= 0) revertRotation();
    else {
      static unsigned long lastCountMs = 0;
      if (millis() - lastCountMs > 500) { lastCountMs = millis(); needRedraw = true; }
    }
  }

  // Touch (v1.4): the screen never sleeps, and a tap gets up to 250 ms of
  // sampling retries. Previously a single instant readTouch() attempt could
  // miss a short tap entirely (pressure still ramping, median-of-5 not yet
  // satisfiable), which felt like needing a double tap; and the old sleep
  // wake consumed the first tap outright. Now: while a press is detected,
  // keep trying until a valid coordinate lands, then act ONCE per press.
  if (touchPressed()) {
    int sx = -1, sy = -1;
    bool got = false;
    unsigned long t0 = millis();
    while (millis() - t0 < 250) {
      if (readTouch(sx, sy)) { got = true; break; }
      if (!touchPressed() && millis() - t0 > 60) break;   // released, no sample: give up
      delay(5);
    }
    if (got && !upActive) {
      // FIRM TAP (v1.8; duration is a setting since v1.10): launching an
      // app from the menu takes a sustained press-and-hold (holdMs --
      // 3 s by default, 0 disables it and a plain tap launches) on its row, so an accidental brush can't
      // fire an app off. A thin accent bar grows along the row's bottom
      // edge while you hold; releasing early cancels. Every other tap in
      // the app (system rows, footers, Options, keyboard) stays instant.
      bool firmHandled = false;
      if (screenState == SCR_MENU && sy >= HEADER_H && sy < SCR_H - FOOTER_H) {
        int slot = (sy - HEADER_H) / ROW_H;
        int idx = menuPage * rowsPerPage() + slot;
        if (idx < appCount && holdMs > 0) {   // app rows only; holdMs 0 = plain tap (v1.10 setting)
          firmHandled = true;
          int rowY = HEADER_H + slot * ROW_H;
          unsigned long holdStart = millis();
          unsigned long lastSeen = holdStart;   // resistive panels flicker:
          bool launched = false;                // tolerate dropouts < 80 ms
          int barW = 0;
          while (true) {
            if (touchPressed()) lastSeen = millis();
            else if (millis() - lastSeen > 80) break;   // really released
            unsigned long held = millis() - holdStart;
            int w = (int)(held * SCR_W / holdMs);
            if (w > SCR_W) w = SCR_W;
            if (w != barW) { barW = w; tft.fillRect(0, rowY + ROW_H - 3, barW, 3, COL_ACCENT); }
            if (held >= (unsigned long)holdMs) { launched = true; break; }
            delay(10);
          }
          if (launched) handleTouch(sx, sy);   // -> handleMenuTap -> launchApp
          else needRedraw = true;              // cancelled: repaint the row/bar away
        }
      }
      if (!firmHandled) handleTouch(sx, sy);
    }
    while (touchPressed()) delay(10);            // one action per press
    lastTouchMs = millis();
  }

  // Header clock refresh on the menu, once a minute.
  if (screenState == SCR_MENU && wifiConnected) {
    String ct = clockText();
    if (ct.length()) {
      int minute = ct.substring(3).toInt();
      if (minute != lastClockMinute) { lastClockMinute = minute; needRedraw = true; }
    }
  }

  // v1.2 async WiFi scan: poll for completion. scanComplete() returns
  // WIFI_SCAN_RUNNING (-1) while scanning and WIFI_SCAN_FAILED (-2) on
  // failure; >= 0 is the network count. A 10 s timeout counts as failed.
  if (scanInProgress) {
    int res = WiFi.scanComplete();
    if (res >= 0) {
      finishScan(res);
    } else if (res == WIFI_SCAN_FAILED || millis() - scanStartMs > 10000) {
      WiFi.scanDelete();
      scanInProgress = false;
      showMessage("WiFi scan failed", "The scan did not complete. Try again from WiFi Setup.", SCR_MENU);
    }
  }

  // v1.1 uploading overlay: callbacks only set flags/counters; all drawing
  // happens here, throttled to every 250 ms, and never while launching.
  if (upActive && screenState != SCR_LAUNCHING) {
    if (millis() - upOverlayMs >= 250) {
      upOverlayMs = millis();
      drawUploading();
    }
  } else if (screenState == SCR_SEARCHING && millis() - scanAnimMs >= 200) {
    scanAnimMs = millis();   // animate the searching bar ~5x per second
    drawCurrent();
  } else if (needRedraw) drawCurrent();
  delay(10);
}
