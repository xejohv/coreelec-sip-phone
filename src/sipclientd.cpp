/*
 * sipclientd v3 — CoreELEC SIP 语音/视频客户端守护进程
 * 协议栈: pjsua2 (PJSIP 2.15.1)
 * 目标: Amlogic-ng / CoreELEC 21.3, armhf
 *
 * 职责:
 *   - 常驻注册(PCMU/PCMA/G722 + H264), 固定本地 SIP/RTP 端口
 *   - 九宫格拨号(经 unix socket 受控)
 *   - 任何来电: 停 Kodi -> fb0 全屏来电页 -> 5s 自动接听
 *   - 无摄像头退语音; 通话中摄像头掉线退语音(不重注册)
 *   - 多媒体短信: 仅 text/plain UTF-8, 收 imdn/iscomposing 只回 200
 *   - 断线/注册失败事件推给 Kodi 侧
 */
#include <pjsua2.hpp>
#include <pj/log.h>
#include <alsa/asoundlib.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}
#include <deque>
#include <condition_variable>

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <linux/fb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cmath>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <chrono>
#include <atomic>
#include <deque>
#include <memory>
#include <functional>
#include <condition_variable>
#include <fstream>
#include <sstream>
#include <algorithm>

#include "font8x8_basic.h"

using namespace pj;

/* ------------------------------------------------------------------ 路径 */
static std::string HOME_DIR = "/storage/.config/sipclient";
static std::string CONF_FILE, LOG_FILE, SOCK_FILE, MSG_FILE;

/* ------------------------------------------------------------------ 日志 */
static std::mutex log_mtx;
static void logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    time_t t = time(NULL);
    struct tm tmv; localtime_r(&t, &tmv);
    char head[32];
    strftime(head, sizeof(head), "%m-%d %H:%M:%S", &tmv);
    std::lock_guard<std::mutex> lk(log_mtx);
    FILE *f = fopen(LOG_FILE.c_str(), "a");
    if (f) { fprintf(f, "%s %s\n", head, buf); fclose(f); }
}

/* pjsua 内部日志转发到 daemon.log，便于定位媒体/声卡问题 */
static void pjLogToFile(int level, const char *data, int len) {
    if (!data || len <= 0) return;
    if (level > 5) return;
    std::string s(data, (size_t)len);
    while (!s.empty() && (s[s.size()-1] == '\n' || s[s.size()-1] == '\r')) s.erase(s.size()-1);
    if (!s.empty()) logf("PJ%d %s", level, s.c_str());
}

/* ------------------------------------------------------------------ 配置 */
struct Config {
    std::string server   = "192.168.10.12";
    int         port     = 5060;
    std::string user     = "6005";
    std::string pass     = "Phone6005!";
    std::string transport= "udp";
    int         sipPort  = 5060;
    int         rtpPort  = 4000;
    std::string audioOut = "";      // 空 = 用 PJSIP 默认播放设备
    std::string audioIn  = "";
    int         autoanswerMs = 5000;
    bool        kodiStop = false;   /* false=Kodi 常驻，只停播放让出声卡 */
    bool        video    = true;
    std::string videoDev = "";      // 空 = 自动找 UVC
    int         videoPort = 5002;   // 本地视频 RTP 端口（SDP 里声明）
    int         logLevel = 3;
    std::string deviceIp = "";      // 空 = 自动探测
};
static Config cfg;

static std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool loadConfig(const std::string &path) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "server") cfg.server = v;
        else if (k == "port") cfg.port = atoi(v.c_str());
        else if (k == "user") cfg.user = v;
        else if (k == "password") cfg.pass = v;
        else if (k == "transport") cfg.transport = v;
        else if (k == "sip_port") cfg.sipPort = atoi(v.c_str());
        else if (k == "rtp_port") cfg.rtpPort = atoi(v.c_str());
        else if (k == "audio_out") cfg.audioOut = v;
        else if (k == "audio_in") cfg.audioIn = v;
        else if (k == "autoanswer_ms") cfg.autoanswerMs = atoi(v.c_str());
        else if (k == "kodi_stop") cfg.kodiStop = (v == "1" || v == "true");
        else if (k == "video") cfg.video = (v == "1" || v == "true");
        else if (k == "video_dev") cfg.videoDev = v;
        else if (k == "video_port") cfg.videoPort = atoi(v.c_str());
        else if (k == "log_level") cfg.logLevel = atoi(v.c_str());
        else if (k == "device_ip") cfg.deviceIp = v;
    }
    return true;
}

/* ------------------------------------------------------------------ fb 叠加层 */
class Fb {
public:
    bool openDev() {
        if (mem) return true;
        int fd = ::open("/dev/fb0", O_RDWR);
        if (fd < 0) { logf("fb: open /dev/fb0 failed %d", errno); return false; }
        struct fb_var_screeninfo vi;
        struct fb_fix_screeninfo fi;
        if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) < 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fi) < 0) {
            logf("fb: ioctl failed"); ::close(fd); return false;
        }
        w = vi.xres; h = vi.yres;
        bpp = vi.bits_per_pixel;
        stride = fi.line_length;
        len = stride * vi.yres_virtual;
        mem = (unsigned char *)mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) { mem = NULL; ::close(fd); logf("fb: mmap failed"); return false; }
        ffd = fd;
        logf("fb: %dx%d bpp=%d stride=%d", w, h, bpp, stride);
        return true;
    }
    void closeDev() {
        if (mem) { munmap(mem, len); mem = NULL; }
        if (ffd >= 0) { ::close(ffd); ffd = -1; }
    }
    int width() const { return w; }
    int height() const { return h; }

    void clear(unsigned int rgb) {
        if (!mem) return;
        for (int y = 0; y < h; ++y) {
            unsigned char *row = mem + (size_t)y * stride;
            for (int x = 0; x < w; ++x) setpx(row, x, rgb);
        }
    }
    /* 文字: scale 为每个像素放大倍数, 8x8 字体 */
    void text(int x0, int y0, const std::string &s, int scale, unsigned int rgb) {
        if (!mem) return;
        int cx = x0;
        for (unsigned char ch : s) {
            if (ch >= 128) ch = '?';
            const char *glyph = font8x8_basic[(int)ch];
            for (int r = 0; r < 8; ++r) {
                unsigned char bits = (unsigned char)glyph[r];
                for (int c = 0; c < 8; ++c) {
                    if (bits & (1 << c)) {
                        for (int dy = 0; dy < scale; ++dy) {
                            int y = y0 + r * scale + dy;
                            if (y < 0 || y >= h) continue;
                            unsigned char *row = mem + (size_t)y * stride;
                            for (int dx = 0; dx < scale; ++dx) {
                                int x = cx + c * scale + dx;
                                if (x >= 0 && x < w) setpx(row, x, rgb);
                            }
                        }
                    }
                }
            }
            cx += 8 * scale;
        }
    }
    void textCenter(int y, const std::string &s, int scale, unsigned int rgb) {
        int tw = (int)s.size() * 8 * scale;
        int x = (w - tw) / 2;
        if (x < 0) x = 0;
        text(x, y, s, scale, rgb);
    }
private:
    void setpx(unsigned char *row, int x, unsigned int rgb) {
        if (bpp == 32) {
            unsigned int *p = (unsigned int *)(row + x * 4);
            *p = rgb;
        } else if (bpp == 16) {
            unsigned short *p = (unsigned short *)(row + x * 2);
            unsigned int r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;
            *p = (unsigned short)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        }
    }
    unsigned char *mem = NULL;
    size_t len = 0;
    int w = 0, h = 0, bpp = 32, stride = 0, ffd = -1;
};
static Fb fb;

static inline long long nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------------ Kodi 控制 */
static std::recursive_mutex kodi_mtx;
static std::mutex tone_mtx;
static bool kodi_stopped = false;

static bool pidofKodi() {
    int rc = system("pidof kodi >/dev/null 2>&1");
    return rc == 0;
}

static bool kodiRpc(const char *method, const std::string &params) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct timeval tv; tv.tv_sec = 2; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(9090);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (::connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { ::close(fd); return false; }
    std::string req = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"") + method +
                      "\",\"params\":" + params + "}\n";
    ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    char buf[512];
    ::recv(fd, buf, sizeof(buf), 0);
    ::close(fd);
    return true;
}

static std::string kodiRpc2(const char *method, const std::string &params) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return "";
    struct timeval tv; tv.tv_sec = 2; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(9090);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (::connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { ::close(fd); return ""; }
    std::string req = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"") + method +
                      "\",\"params\":" + params + "}\n";
    ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
    std::string out;
    char buf[1024];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, (size_t)n);
        if (out.find('}') != std::string::npos) break;
    }
    ::close(fd);
    return out;
}

/* SIP 视频流很轻（≈720p15），Amlogic 硬解吃不了实时裸流，软解反而稳。
   播放前临时关掉 amcodec，挂断后还原用户设置。 */
static std::string g_amcodecOrig;

static void amcodecOff() {
    std::string r = kodiRpc2("Settings.GetSettingValue", "{\"setting\":\"videoplayer.useamcodec\"}");
    if (r.find("\"value\":true") != std::string::npos) g_amcodecOrig = "true";
    else if (r.find("\"value\":false") != std::string::npos) g_amcodecOrig = "false";
    else g_amcodecOrig.clear();
    if (g_amcodecOrig != "false")
        kodiRpc("Settings.SetSettingValue", "{\"setting\":\"videoplayer.useamcodec\",\"value\":false}");
    logf("kodi: amcodec off (orig=%s)", g_amcodecOrig.empty() ? "?" : g_amcodecOrig.c_str());
}

static void amcodecRestore() {
    if (g_amcodecOrig == "true") {
        kodiRpc("Settings.SetSettingValue", "{\"setting\":\"videoplayer.useamcodec\",\"value\":true}");
        logf("kodi: amcodec restored");
    }
    g_amcodecOrig.clear();
}

/* 首个 TS 包写出的墙钟毫秒，用于闭环测延迟 */
static std::atomic<long long> g_tsStartMs{0};
static std::atomic<int> g_catchupRun{0};
static std::atomic<long long> g_throttleUntilMs{0};
static std::atomic<long long> g_tsT0Ms{0};   /* Kodi 初始化期只喂稀疏关键帧 */

/* Kodi 的 position 对无索引流恒为 0，进度统一从 time/totaltime 字段算 */
static double jsonNumField(const std::string &obj, const char *name) {
    std::string pat = std::string("\"") + name + "\":";
    size_t p = obj.find(pat);
    if (p == std::string::npos) return 0.0;
    return atof(obj.c_str() + p + pat.size());
}

static double jsonTimeSecs(const std::string &js, const char *key) {
    size_t k = js.find(key);
    if (k == std::string::npos) return -1.0;
    size_t b = js.find("{", k);
    if (b == std::string::npos) return -1.0;
    size_t e = js.find("}", b);
    if (e == std::string::npos) return -1.0;
    std::string o = js.substr(b, e - b);
    return jsonNumField(o, "hours") * 3600.0 + jsonNumField(o, "minutes") * 60.0
         + jsonNumField(o, "seconds") + jsonNumField(o, "milliseconds") / 1000.0;
}

/* Player.Open 的返回值要真判断，"error" 出现即失败 */
static bool kodiCall(const char *method, const std::string &params) {
    std::string r = kodiRpc2(method, params);
    if (r.empty()) return false;
    if (r.find("\"error\"") != std::string::npos) return false;
    return r.find("\"result\"") != std::string::npos;
}

/* 纯 /storage/... 路径 Kodi 偶发拒收，补 file:// 再试 */
static std::string kodiFileScheme(const std::string &item) {
    size_t p = item.find("\"file\":\"");
    if (p == std::string::npos) return item;
    size_t q = p + 8;
    size_t e = item.find("\"", q);
    if (e == std::string::npos || e <= q) return item;
    std::string v = item.substr(q, e - q);
    if (v.find("://") != std::string::npos) return item;
    if (v.empty() || v[0] != '/') return item;
    std::string out = item;
    out.insert(q, "file://");
    return out;
}

/* 恢复信息落盘：daemon 若在通话中异常退出，插件侧据此接管恢复 */
static void writeResumeFile(const std::string &item, double pos) {
    FILE *f = fopen("/storage/.config/sipclient/resume.json", "w");
    if (!f) return;
    fprintf(f, "{\"item\":%s,\"pos\":%.1f,\"ts\":%ld}\n", item.c_str(), pos, (long)time(NULL));
    fclose(f);
}

static void clearResumeFile() {
    unlink("/storage/.config/sipclient/resume.json");
}

/* 停视频与恢复播放不能并行：先停干净，再开播放 */
static std::atomic<int> g_vstopBusy{0};

/* 通话前记下正在播放的内容，挂断后恢复（直播频道 / 本地影视 / 插件影视） */
static std::mutex g_resumeMtx;
static std::string g_resumeItem;
static double g_resumePos = 0;

static void kodiCapturePlaying() {
    std::string r = kodiRpc2("Player.GetActivePlayers", "{}");
    if (r.empty() || r.find("\"result\":[]") != std::string::npos) {
        std::lock_guard<std::mutex> lk(g_resumeMtx);
        g_resumeItem.clear();
        g_resumePos = 0;
        return;
    }
    std::string pid = "1";
    size_t p = r.find("\"playerid\":");
    if (p != std::string::npos) {
        size_t e = r.find_first_of(",}", p + 11);
        if (e != std::string::npos) {
            std::string num = r.substr(p + 11, e - p - 11);
            while (!num.empty() && num[0] == ' ') num = num.substr(1);
            if (!num.empty()) pid = num;
        }
    }
    std::string pr = kodiRpc2("Player.GetProperties",
        "{\"playerid\":" + pid + ",\"properties\":[\"position\",\"percentage\",\"time\",\"totaltime\"]}");
    double pos = jsonTimeSecs(pr, "\"time\":");
    if (pos < 0) pos = 0;
    double total = jsonTimeSecs(pr, "\"totaltime\":");
    /* 片头 5 秒内、片尾 15 秒内不必回跳 */
    if (total > 0 && (pos < 5.0 || pos > total - 15.0)) pos = 0;

    std::string it = kodiRpc2("Player.GetItem", "{\"playerid\":" + pid + ",\"properties\":[\"file\"]}");
    if (it.empty()) return;
    /* 报文里第一个 "id": 是 JSON-RPC 自己的 id，必须从 "item": 之后开始找 */
    size_t ip = it.find("\"item\":");
    if (ip != std::string::npos) it = it.substr(ip);
    std::string item;
    if (it.find("\"type\":\"channel\"") != std::string::npos) {
        size_t p2 = it.find("\"id\":");
        if (p2 == std::string::npos) return;
        size_t e2 = it.find_first_of(",}", p2 + 5);
        if (e2 == std::string::npos) return;
        std::string num = it.substr(p2 + 5, e2 - p2 - 5);
        if (num.empty()) return;
        item = "{\"channelid\":" + num + "}";
        pos = 0;   /* 直播没有进度可续 */
    } else {
        size_t q = it.find("\"file\":\"");
        if (q == std::string::npos) return;
        size_t b = q + 8, en = it.find("\"", b);
        if (en == std::string::npos || en <= b) return;
        std::string raw = it.substr(b, en - b), out;
        for (size_t k = 0; k < raw.size(); ++k) {
            if (raw[k] == '\\' && k + 1 < raw.size()) { out += raw[k + 1]; ++k; }
            else out += raw[k];
        }
        if (out.empty()) return;
        std::string esc;
        for (size_t k = 0; k < out.size(); ++k) {
            char c = out[k];
            if (c == '"' || c == '\\') esc += '\\';
            esc += c;
        }
        item = "{\"file\":\"" + esc + "\"}";
    }
    {
        std::lock_guard<std::mutex> lk(g_resumeMtx);
        g_resumeItem = item;
        g_resumePos = pos;
    }
    writeResumeFile(item, pos);
    logf("kodi: saved playing %s pos=%.1f", item.c_str(), pos);
}

static void kodiResumePlaying() {
    std::string f;
    double pos = 0;
    {
        std::lock_guard<std::mutex> lk(g_resumeMtx);
        f.swap(g_resumeItem);
        pos = g_resumePos;
        g_resumePos = 0;
    }
    if (f.empty()) { logf("kodi: resume skipped (nothing saved)"); return; }
    for (int i = 0; i < 40 && g_vstopBusy.load(); i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    logf("kodi: resume begin %s pos=%.1f", f.c_str(), pos);
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    bool isChannel = f.find("\"channelid\":") != std::string::npos;
    bool ok;
    if (isChannel) {
        ok = kodiCall("Player.Open", "{\"item\":" + f + "}");
    } else {
        ok = kodiCall("Player.Open", "{\"item\":" + f + ",\"options\":{\"resume\":true}}");
        if (!ok) ok = kodiCall("Player.Open", "{\"item\":" + f + "}");
        if (!ok) {
            std::string f2 = kodiFileScheme(f);
            if (f2 != f) {
                logf("kodi: retry with file:// scheme");
                ok = kodiCall("Player.Open", "{\"item\":" + f2 + "}");
                if (!ok) ok = kodiCall("Player.Open", "{\"item\":" + f2 + ",\"options\":{\"resume\":true}}");
            }
        }
    }
    if (ok && !isChannel && pos > 5.0) {
        /* 等播放器真出画再跳；Player.Seek 的 time 对象必须四个字段齐全 */
        double t = 0;
        for (int i = 0; i < 24; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            std::string st = kodiRpc2("Player.GetProperties",
                "{\"playerid\":1,\"properties\":[\"time\"]}");
            t = jsonTimeSecs(st, "\"time\":");
            if (t > 0.3) break;
        }
        int hs = (int)(pos / 3600.0);
        int tot = (int)(pos * 1000.0);
        int mi = (tot / 60000) % 60;
        int se = (tot / 1000) % 60;
        int ml = tot % 1000;
        bool seeked = false;
        for (int k = 0; k < 3 && !seeked; k++) {
            char buf[240];
            snprintf(buf, sizeof(buf),
                "{\"playerid\":1,\"value\":{\"time\":{\"hours\":%d,\"minutes\":%d,\"seconds\":%d,\"milliseconds\":%d}}}",
                hs, mi, se, ml);
            if (kodiRpc("Player.Seek", buf)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(900));
                std::string st2 = kodiRpc2("Player.GetProperties",
                    "{\"playerid\":1,\"properties\":[\"time\"]}");
                double t2 = jsonTimeSecs(st2, "\"time\":");
                double d = t2 - pos;
                if (t2 > 0 && d > -8.0 && d < 8.0) seeked = true;
            }
            if (!seeked) std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        }
        logf(seeked ? "kodi: seek back to %.1f ok" : "kodi: seek back to %.1f FAILED (unseekable?)", pos);
    }
    if (ok) clearResumeFile();
    else logf("kodi: resume failed, keep resume.json for plugin watchdog");
    logf("kodi: resume %s (%s)", f.c_str(), ok ? "ok" : "fail");
}

/* 停掉正在播放的片子，把 ALSA 让给 pjsua（Kodi 进程留着，画面还能用） */
static void kodiStopPlayback() {
    kodiCapturePlaying();
    bool ok = kodiRpc("Input.ExecuteAction", "{\"action\":\"stop\"}");
    if (!ok) kodiRpc("Player.Stop", "{\"playerid\":1}");
    logf("kodi: playback stop (%s)", ok ? "ok" : "fallback");
}

static void kodiStopAsync() {
    if (cfg.kodiStop) {
        std::thread([] {
            std::lock_guard<std::recursive_mutex> lk(kodi_mtx);
            if (kodi_stopped) return;
            kodi_stopped = true;
            logf("kodi: stop (full)");
            system("systemctl stop kodi >/dev/null 2>&1");
        }).detach();
        return;
    }
    std::thread([] {
        kodiStopPlayback();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }).detach();
}

static void kodiStartAsync() {
    if (!cfg.kodiStop) return;          /* Kodi 没停过，无需恢复 */
    std::thread([] {
        std::lock_guard<std::recursive_mutex> lk(kodi_mtx);
        if (!kodi_stopped) return;
        kodi_stopped = false;
        logf("kodi: start (full)");
        system("systemctl start kodi >/dev/null 2>&1");
    }).detach();
}

/* 拨号线程里同步让出设备，400ms 足够 Kodi 关掉 AE sink */
static void kodiYieldForCall() {
    if (cfg.kodiStop) { kodiStopAsync(); return; }
    kodiStopPlayback();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
}

/* 生成 8k/mono/16bit 的循环提示音 */
static void mkTone(const std::string &path, int secs, int f1, int f2,
                   double onSec, double cycleSec) {
    const int rate = 8000;
    int total = secs * rate;
    if (total <= 0) return;
    std::vector<short> pcm((size_t)total, 0);
    int onN = (int)(onSec * rate), cycN = (int)(cycleSec * rate);
    if (onN < 1) onN = 1;
    if (cycN <= onN) cycN = onN + 1;
    int edge = rate / 50;
    for (int i = 0; i < total; ++i) {
        int phase = i % cycN;
        if (phase >= onN) continue;
        double t = (double)i / rate;
        double v = sin(2.0 * M_PI * f1 * t) * 0.33;
        if (f2 > 0) v += sin(2.0 * M_PI * f2 * t) * 0.33;
        double g = 1.0;
        if (phase < edge) g = (double)phase / edge;
        else if (phase > onN - edge) g = (double)(onN - phase) / edge;
        if (g < 0) g = 0;
        pcm[(size_t)i] = (short)(v * g * 32000);
    }
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) return;
    int32_t chunk = total * 2 + 36, sub1 = 16, rate32 = rate, byteRate = rate * 2;
    int16_t fmt = 1, ch = 1, bits = 16, blockAlign = 2;
    int32_t dataLen = total * 2;
    fwrite("RIFF", 1, 4, f); fwrite(&chunk, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
    fwrite(&sub1, 4, 1, f); fwrite(&fmt, 2, 1, f); fwrite(&ch, 2, 1, f);
    fwrite(&rate32, 4, 1, f); fwrite(&byteRate, 4, 1, f);
    fwrite(&blockAlign, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&dataLen, 4, 1, f);
    fwrite(pcm.data(), 2, (size_t)total, f);
    fclose(f);
}

/* ------------------------------------------------------------------ 全局状态 */
enum CallState { ST_IDLE = 0, ST_DIALING, ST_RINGING, ST_INCALL };

static std::recursive_mutex gm;
static CallState g_state = ST_IDLE;
static std::string g_peer;
static time_t g_call_start = 0;
static double g_answer_at = 0;          // ringing 时计划接听的时间点(monotonic)
static bool g_registered = false;
static std::string g_reg_reason;
static bool g_offline_notified = false;

static double nowSec() {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ 控制通道 */
static std::mutex cli_mtx;
static std::vector<int> clients;

static void pushLine(const std::string &line) {
    std::string s = line + "\n";
    std::lock_guard<std::mutex> lk(cli_mtx);
    for (size_t i = 0; i < clients.size();) {
        ssize_t n = ::send(clients[i], s.data(), s.size(), MSG_NOSIGNAL);
        if (n < 0) { ::close(clients[i]); clients.erase(clients.begin() + i); }
        else ++i;
    }
}

static std::string jsonEsc(const std::string &s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += (char)c;
        }
    }
    return o;
}

/* ------------------------------------------------------------------ 摄像头探测 */
static bool isCaptureDevice(const std::string &node) {
    std::string p = "/sys/class/video4linux/" + node + "/device";
    char buf[512];
    ssize_t n = ::readlink(p.c_str(), buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return std::string(buf).find("/usb") != std::string::npos;
}

static std::string findUvc() {
    if (!cfg.videoDev.empty()) return cfg.videoDev;
    DIR *d = opendir("/sys/class/video4linux");
    if (!d) return "";
    std::string found;
    struct dirent *e;
    while ((e = readdir(d))) {
        std::string name = e->d_name;
        if (name.rfind("video", 0) != 0) continue;
        if (isCaptureDevice(name)) { found = "/dev/" + name; break; }
    }
    closedir(d);
    return found;
}

static std::string camName(const std::string &dev) {
    if (dev.empty()) return "";
    size_t pos = dev.rfind('/');
    std::string node = (pos == std::string::npos) ? dev : dev.substr(pos + 1);
    std::ifstream f("/sys/class/video4linux/" + node + "/name");
    std::string n;
    if (f) std::getline(f, n);
    return n;
}

/* ------------------------------------------------------------------ pjsua2 */
class SipApp;
static SipApp *app = nullptr;
static std::string runOnMain(std::function<std::string()> fn, int timeoutMs = 3000);
static void postJob(std::function<std::string()> fn, long long delayMs = 0);
static void notifyCallEnded();

static void notifyCallEnded();
static void notifyCallGone(pj::Call *c);
static void ringStartAsync();
static void ringStopAsync();

static std::string userOf(const std::string &uri) {
    size_t c = uri.find(':');
    std::string s = (c == std::string::npos) ? uri : uri.substr(c + 1);
    size_t at = s.find('@');
    if (at != std::string::npos) s = s.substr(0, at);
    size_t sc = s.find(';');
    if (sc != std::string::npos) s = s.substr(0, sc);
    return s;
}


/* ===================== 自定义 ALSA 音频端口 =====================
   为什么不用 pjmedia 的 ALSA 后端：它在 Amlogic(SPDIF-B) 上只跑一个
   period 就 XRUN，hw_ptr 卡死、conf bridge 不 tick（实测 512 帧）。
   这里把播放/采集彻底接管：pjsua 只用 null snd dev 做 conf tick，
   真实声卡由 alsa-lib 阻塞读写 + 环形缓冲驱动。
*/

/* ---------------- 视频接收：RTP/H.264 -> MPEG-TS -> 本地 UDP -> Kodi 硬解 ---------------- */
static std::vector<unsigned char> g_sdpSps, g_sdpPps;

static void b64dec(const std::string &in, std::vector<unsigned char> &out) {
    static int T[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; i++) T[i] = -1;
        const char *a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; i++) T[(unsigned char)a[i]] = i;
        init = true;
    }
    int val = 0, bits = 0;
    for (size_t i = 0; i < in.size(); i++) {
        int c = T[(unsigned char)in[i]];
        if (c < 0) continue;
        val = (val << 6) | c; bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((unsigned char)((val >> bits) & 0xff)); }
    }
}

class VideoRx {
public:
    int port = 5002;
    std::string outUrl = "udp://127.0.0.1:5104?pkt_size=1316";
    int sock = -1;
    std::thread th;
    std::atomic<bool> run{false};
    std::atomic<bool> outReady{false};
    std::atomic<bool> firstFrame{false};
    bool hdrWarned = false;
    AVFormatContext *oc = nullptr;
    AVStream *st = nullptr;         /* video */
    AVStream *at = nullptr;         /* audio */
    AVCodecContext *aenc = nullptr;
    AVFrame *aframe = nullptr;
    AVPacket *apkt = nullptr;
    std::mutex mout;                /* 保护 oc 及音频编码器 */
    std::vector<unsigned char> fu;
    std::vector<unsigned char> sps, pps;
    uint32_t lastRtpTs = 0;
    bool hasTs = false, started = false;
    long long basePts = 0;
    bool aPtsInit = false;
    long long lastSyncLog = 0;
    std::atomic<long long> lastAudioMs{0};
    int aRate = 16000;
    long long aSamples = 0;
    std::vector<short> apcm;
    std::atomic<unsigned long> npk{0}, nfr{0}, nbad{0}, anf{0};
    int ptHist[128] = {0};
    int nalHist[32] = {0};
    int fuS = 0, fuE = 0;
    size_t fuMax = 0;

    bool open(int p, const std::string &url) {
        port = p; outUrl = url;
        sock = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0) { logf("vtx: socket fail"); return false; }
        int rb = 4 * 1024 * 1024;
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons((unsigned short)port);
        if (::bind(sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
            logf("vtx: bind %d fail (%s)", port, strerror(errno));
            ::close(sock); sock = -1; return false;
        }
        avformat_network_init();
        if (sps.empty() && !g_sdpSps.empty()) sps = g_sdpSps;
        if (pps.empty() && !g_sdpPps.empty()) pps = g_sdpPps;
        if (!sps.empty()) logf("vtx: preset sps/pps %zu/%zu from sdp", sps.size(), pps.size());
        run = true;
        th = std::thread(&VideoRx::loop, this);
        logf("vtx: listening udp:%d -> %s (lazy header)", port, outUrl.c_str());
        return true;
    }

    /* 从 SPS 里取真实分辨率，PMT 写对了 Amlogic 才肯走硬解 */
    struct BitR {
        const unsigned char *d; size_t n; size_t pos;
        BitR(const unsigned char *dd, size_t nn) : d(dd), n(nn), pos(0) {}
        int u1() { if (pos >= n * 8) return 0; int b = (d[pos >> 3] >> (7 - (pos & 7))) & 1; pos++; return b; }
        unsigned u(int k) { unsigned v = 0; for (int i = 0; i < k; i++) v = (v << 1) | (unsigned)u1(); return v; }
        unsigned ue() { int z = 0; while (pos < n * 8 && u1() == 0) z++; if (z == 0) return 0; return ((1u << z) - 1) + u(z); }
        int se() { unsigned v = ue(); return (v & 1) ? (int)((v + 1) / 2) : -(int)(v / 2); }
    };

    bool spsDim(int &w, int &h) {
        if (sps.size() < 4) return false;
        std::vector<unsigned char> rb;
        int zeros = 0;
        for (size_t i = 0; i < sps.size(); i++) {
            if (zeros >= 2 && sps[i] == 3) { zeros = 0; continue; }
            rb.push_back(sps[i]);
            zeros = (sps[i] == 0) ? zeros + 1 : 0;
        }
        BitR br(rb.data() + 1, rb.size() - 1);
        unsigned profile = br.u(8);
        br.u(8); br.u(8);
        br.ue();
        if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
            profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 ||
            profile == 139 || profile == 134 || profile == 135) {
            unsigned chroma = br.ue();
            if (chroma == 3) br.u1();
            br.ue(); br.ue(); br.u1();
            if (br.u1()) for (int i = 0; i < 8; i++) { if (i != 3) br.se(); }
        }
        br.ue();
        unsigned poc = br.ue();
        if (poc == 0) br.ue();
        else if (poc == 1) {
            br.u1(); br.se(); br.se();
            unsigned n = br.ue();
            if (n > 64) return false;
            for (unsigned i = 0; i < n; i++) br.se();
        }
        br.ue(); br.u1();
        unsigned wMb = br.ue() + 1;
        unsigned hMu = br.ue() + 1;
        unsigned frameOnly = br.u1();
        if (!frameOnly) br.u1();
        br.u1();
        if (wMb == 0 || hMu == 0 || wMb > 300 || hMu > 300) return false;
        w = (int)wMb * 16;
        h = (int)hMu * 16 * (frameOnly ? 1 : 2);
        return true;
    }

    /* 收到 SPS/PPS 之后才建输出上下文：把 SPS/PPS 塞进 extradata，
       PMT 里带上参数集，Kodi/Amlogic 才能从第一帧起硬解 */
    bool setupOutput() {
        if (outReady) return true;
        if (sps.empty() || pps.empty()) return false;
        if (avformat_alloc_output_context2(&oc, NULL, "mpegts", outUrl.c_str()) < 0 || !oc) {
            logf("vtx: alloc out ctx fail");
            return false;
        }
        st = avformat_new_stream(oc, NULL);
        if (!st) { logf("vtx: new stream fail"); return false; }
        st->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        st->codecpar->codec_id = AV_CODEC_ID_H264;
        {
            int sw = 0, sh = 0;
            if (spsDim(sw, sh)) { st->codecpar->width = sw; st->codecpar->height = sh; }
            else { st->codecpar->width = 640; st->codecpar->height = 480; }
            logf("vtx: sps dim %dx%d", st->codecpar->width, st->codecpar->height);
        }
        st->time_base = AVRational{1, 90000};
        st->avg_frame_rate = AVRational{15, 1};
        {
            std::vector<unsigned char> ext;
            static const unsigned char sc[4] = {0, 0, 0, 1};
            ext.insert(ext.end(), sc, sc + 4);
            ext.insert(ext.end(), sps.begin(), sps.end());
            ext.insert(ext.end(), sc, sc + 4);
            ext.insert(ext.end(), pps.begin(), pps.end());
            st->codecpar->extradata = (uint8_t *)av_mallocz(ext.size() + AV_INPUT_BUFFER_PADDING_SIZE);
            if (st->codecpar->extradata) {
                memcpy(st->codecpar->extradata, ext.data(), ext.size());
                st->codecpar->extradata_size = (int)ext.size();
            }
        }

        /* 音轨：AAC-LC，把 SIP 收到的 PCM 编进 TS，由 Kodi 统一出声 */
        const AVCodec *ac = nullptr;   /* TS 只放视频：Kodi 一旦拿到音轨就会独占 ALSA，daemon 直出就没声了 */
        logf("vtx: audio rate in = %d", aRate);
        if (aRate < 16000) aRate = 16000;      /* MP2 最低 16k，麦克风 8k 会退化，这里直接要求 16k */
        if (ac) {
            aenc = avcodec_alloc_context3(ac);
            if (aenc) {
                aenc->sample_fmt = AV_SAMPLE_FMT_S16;
                aenc->sample_rate = aRate;
                aenc->channel_layout = AV_CH_LAYOUT_MONO;
                aenc->channels = 1;
                aenc->bit_rate = 64000;
                aenc->time_base = AVRational{1, aRate};
                if (avcodec_open2(aenc, ac, NULL) == 0) {
                    at = avformat_new_stream(oc, NULL);
                    if (at) {
                        at->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
                        at->codecpar->codec_id = AV_CODEC_ID_MP2;
                        at->codecpar->sample_rate = aRate;
                        at->codecpar->channels = 1;
                        at->codecpar->channel_layout = AV_CH_LAYOUT_MONO;
                        at->codecpar->bit_rate = 64000;
                        at->time_base = AVRational{1, 90000};
                        aframe = av_frame_alloc();
                        apkt = av_packet_alloc();
                        logf("vtx: mp2 track %d Hz mono (frame=%d)", aRate, aenc->frame_size);
                    }
                } else {
                    avcodec_free_context(&aenc);
                    aenc = nullptr;
                }
            }
        }
        if (!aenc) logf("vtx: no aac encoder, video only");

        if (oc->oformat->flags & AVFMT_NOFILE) {
        } else if (avio_open(&oc->pb, outUrl.c_str(), AVIO_FLAG_WRITE) < 0) {
            logf("vtx: avio_open %s fail", outUrl.c_str());
            avformat_free_context(oc); oc = nullptr; st = nullptr; at = nullptr;
            return false;
        }
        oc->max_delay = 0;              /* 不缓冲，立即出包 */
        oc->max_interleave_delta = 100000;  /* 交错最多等 0.1s */
        AVDictionary *mopt = NULL;
        av_dict_set(&mopt, "mpegts_flags", "+resend_headers", 0);
        av_dict_set(&mopt, "muxdelay", "0", 0);
        av_dict_set(&mopt, "pcr_period", "20", 0);
        int whr = avformat_write_header(oc, &mopt);
        av_dict_free(&mopt);
        if (whr < 0) {
            logf("vtx: write_header fail");
            if (oc->pb) avio_closep(&oc->pb);
            avformat_free_context(oc); oc = nullptr; st = nullptr; at = nullptr;
            return false;
        }
        outReady = true;
        logf("vtx: header written (sps %zu pps %zu)", sps.size(), pps.size());
        return true;
    }

    void stop() {
        bool was = run.exchange(false);
        hasTs = false; basePts = 0; lastRtpTs = 0; hdrWarned = false; g_tsT0Ms = 0;
        if (sock >= 0) { ::close(sock); sock = -1; }   /* 无条件释放端口 */
        if (was && th.joinable()) th.join();
        {
            std::lock_guard<std::mutex> lk(mout);
            if (oc) {
                av_write_trailer(oc);
                if (oc->pb) avio_closep(&oc->pb);
                avformat_free_context(oc);
                oc = nullptr; st = nullptr; at = nullptr;
            }
            if (aenc) avcodec_free_context(&aenc);
            if (aframe) av_frame_free(&aframe);
            if (apkt) av_packet_free(&apkt);
            outReady = false;
        }
        char hb[1024]; int off = 0;
        hb[0] = 0;
        for (int i = 0; i < 128; i++) if (ptHist[i] && off < 900) off += snprintf(hb + off, sizeof(hb) - off, " %d:%d", i, ptHist[i]);
        logf("vtx: pt%s", hb);
        off = 0; hb[0] = 0;
        for (int i = 0; i < 32; i++) if (nalHist[i] && off < 700) off += snprintf(hb + off, sizeof(hb) - off, " %d:%d", i, nalHist[i]);
        logf("vtx: nal%s fuS=%d fuE=%d fuMax=%zu", hb, fuS, fuE, fuMax);
        logf("vtx: stopped pk=%lu fr=%lu bad=%lu afr=%lu", npk.load(), nfr.load(), nbad.load(), anf.load());
    }

    /* SIP 收到的远端 PCM（S16_LE 单声道）投进来，编成 AAC 混进 TS */
    void pushAudio(const unsigned char *pcm, size_t bytes, int rate) {
        if (!run || !outReady) return;
        if (g_throttleUntilMs.load() > 0 && nowMs() < g_throttleUntilMs.load()) { lastAudioMs = nowMs(); return; }
        std::lock_guard<std::mutex> lk(mout);
        lastAudioMs = nowMs();
        long long durMs = (rate > 0 && bytes >= 2) ? (long long)((bytes / 2) * 1000 / (size_t)rate) : 20;
        if (!g_tsT0Ms.load()) g_tsT0Ms = nowMs();
        long long start90 = (nowMs() - g_tsT0Ms.load()) * 90;
        if (start90 < 0) start90 = 0;
        if (!aenc || !aframe || !apkt) return;
        if (rate > 0 && rate != aRate) { aRate = rate; }
        size_t ns = bytes / 2;
        const short *sp = (const short *)pcm;
        if (rate > 0 && rate < aRate) {
            /* 简单 2 倍上采，8k -> 16k，避免声音变慢 */
            for (size_t i = 0; i + 1 < ns; i++) {
                apcm.push_back(sp[i]);
                apcm.push_back((short)(((int)sp[i] + (int)sp[i + 1]) / 2));
            }
            if (ns) apcm.push_back(sp[ns - 1]);
        } else if (rate > 0 && rate > aRate) {
            size_t step = (size_t)(rate / aRate);
            for (size_t i = 0; i < ns; i += step) apcm.push_back(sp[i]);
        } else {
            apcm.insert(apcm.end(), sp, sp + ns);
        }
        int fs = aenc->frame_size > 0 ? aenc->frame_size : 1024;
        while ((int)apcm.size() >= fs) {
            av_frame_unref(aframe);
            aframe->nb_samples = fs;
            aframe->format = aenc->sample_fmt;
            aframe->channel_layout = aenc->channel_layout;
            aframe->sample_rate = aenc->sample_rate;
            if (av_frame_get_buffer(aframe, 0) < 0) { apcm.clear(); return; }
            if (aenc->sample_fmt == AV_SAMPLE_FMT_S16) {
                memcpy(aframe->data[0], apcm.data(), (size_t)fs * 2);
            } else {
                float *dst = (float *)aframe->data[0];
                for (int i = 0; i < fs; i++) dst[i] = (float)apcm[(size_t)i] / 32768.0f;
            }
            long long want = start90 * (long long)aRate / 90000;
            if (!aPtsInit) { aPtsInit = true; aSamples = want; }
            else if (llabs(want - aSamples) > (long long)aRate / 10) aSamples = want;  /* 超 100ms 重锚，消除漂移 */
            aframe->pts = aSamples;
            apcm.erase(apcm.begin(), apcm.begin() + fs);
            aSamples += fs;
            if (avcodec_send_frame(aenc, aframe) < 0) continue;
            while (avcodec_receive_packet(aenc, apkt) == 0) {
                apkt->stream_index = at->index;
                apkt->pts = apkt->dts = av_rescale_q(apkt->pts, AVRational{1, aRate}, AVRational{1, 90000});
                av_write_frame(oc, apkt);
                if (oc->pb) avio_flush(oc->pb);
                anf++;
            }
        }
        if (apcm.size() > 16000) apcm.clear();   /* 防积压 */
    }

    void loop() {
        logf("vtx: rx loop start sock=%d", sock);
        std::vector<unsigned char> buf(65536);
        struct timeval tv{0, 200000};
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        while (run) {
            /* 静音保底：只在真实音频断流时补空隙，避免与真实 PCM 叠加把音频时钟推快 */
            if (outReady && aRate > 0) {
                long long now = nowMs();
                if (lastAudioMs == 0) lastAudioMs = now;
                long long ms = now - lastAudioMs;
                if (ms >= 20) {
                    int ns = (int)((long long)aRate * ms / 1000);
                    if (ns > 0 && ns <= aRate / 2) {
                        std::vector<short> z((size_t)ns, 0);
                        pushAudio((const unsigned char *)z.data(), z.size() * 2, aRate);
                    } else {
                        lastAudioMs = now;   /* 断太久，重置基准别一次性补一大段 */
                    }
                }
            }
            ssize_t n = ::recv(sock, buf.data(), buf.size(), 0);
            if (n > 0 && npk < 60) logf("vtx: got %ld bytes pt=%d p0=%02x p1=%02x", (long)n, buf[1] & 0x7f, buf[12], n > 13 ? buf[13] : 0);
            if (n <= 12) { if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { logf("vtx: recv err %d", errno); break; } continue; }
            npk++;
            const unsigned char *q = buf.data() + 12;
            size_t pn = (size_t)n - 12;
            int pt = buf[1] & 0x7f;
            if (pt < 128) ptHist[pt]++;
            if (pt < 96) { if (npk < 20) logf("vtx: skip pt=%d len=%ld", pt, (long)n); continue; }                 /* 只看动态 payload type */
            if (pn == 0) continue;
            onPayload(q, pn, (uint32_t)((buf[4]<<24)|(buf[5]<<16)|(buf[6]<<8)|buf[7]));
        }
    }

    void onPayload(const unsigned char *d, size_t n, uint32_t ts) {
        int t = d[0] & 0x1f;
        if (t < 32) nalHist[t]++;
        if (t == 7 || t == 8) {                    /* 参数集：收进 AU，不单独成帧 */
            if (t == 7) {
                if (sps.size() != n || memcmp(sps.data(), d, n) != 0) {
                    sps.assign(d, d + n);
                    logf("vtx: SPS %zu bytes", n);
                }
            } else {
                if (pps.size() != n || memcmp(pps.data(), d, n) != 0) {
                    pps.assign(d, d + n);
                    logf("vtx: PPS %zu bytes", n);
                }
            }
            addNal(d, n);
            return;
        }
        if (t >= 1 && t <= 23) {                   /* 单 NAL */
            addNal(d, n);
            flushAu(ts);
        } else if (t == 24) {                      /* STAP-A */
            size_t i = 1;
            while (i + 2 <= n) {
                size_t sz = ((size_t)d[i] << 8) | d[i+1];
                i += 2;
                if (i + sz > n) break;
                addNal(d + i, sz);
                i += sz;
            }
            flushAu(ts);
        } else if (t == 28) {                      /* FU-A */
            if (n < 2) return;
            int fuType = d[1] & 0x1f;
            bool startB = (d[1] & 0x80) != 0;
            bool endB = (d[1] & 0x40) != 0;
            if (startB) {
                fuS++;
                fu.clear();
                fu.push_back((unsigned char)((d[0] & 0xe0) | fuType));
                fu.insert(fu.end(), d + 2, d + n);
            } else if (!fu.empty()) {
                fu.insert(fu.end(), d + 2, d + n);
            }
            if (endB) {
                fuE++;
                if (fu.size() > fuMax) fuMax = fu.size();
                if (!fu.empty()) addNal(fu.data(), fu.size());
                fu.clear();
                flushAu(ts);
            }
        } else {
            nbad++;
        }
    }

    std::vector<unsigned char> au;

    static void putNal(std::vector<unsigned char> &v, const unsigned char *nal, size_t n) {
        static const unsigned char sc[4] = {0, 0, 0, 1};
        v.insert(v.end(), sc, sc + 4);
        v.insert(v.end(), nal, nal + n);
    }

    void addNal(const unsigned char *nal, size_t n) {
        if (n == 0) return;
        int t = nal[0] & 0x1f;
        bool idr = (t == 5);
        if (idr && !sps.empty() && !pps.empty()) {
            bool hasSps = false;
            for (size_t i = 0; i + 4 < au.size(); i++)
                if (au[i] == 0 && au[i+1] == 0 && au[i+2] == 0 && au[i+3] == 1 && (au[i+4] & 0x1f) == 7) { hasSps = true; break; }
            if (!hasSps) { putNal(au, sps.data(), sps.size()); putNal(au, pps.data(), pps.size()); }
        }
        putNal(au, nal, n);
    }

    double aPtsWall() { return (double)aSamples / (double)(aRate > 0 ? aRate : 1); }

    void flushAu(uint32_t rtpTs) {
        if (au.empty()) return;
        /* Kodi 打开后约 4s 才出首帧，这段时间全速送会在接收缓冲堆下 2~4s 旧画面，
           播放端永远追不上。这里只放行稀疏关键帧，Kodi 就绪后再恢复实时码率。 */
        if (g_throttleUntilMs.load() > 0) {
            long long tn = nowMs();
            if (tn < g_throttleUntilMs.load()) {
                bool key = false;
                for (size_t i = 0; i + 4 < au.size(); i++)
                    if (au[i]==0 && au[i+1]==0 && au[i+2]==0 && au[i+3]==1 && (au[i+4] & 0x1f) == 5) { key = true; break; }
                static long long lastKeep = 0;
                if (!key || tn - lastKeep < 600) { au.clear(); return; }
                lastKeep = tn;
            } else {
                g_throttleUntilMs = 0;
        g_tsT0Ms = 0;
                logf("vtx: throttle off, realtime resume");
            }
        }
        if (!outReady) {
            if (!setupOutput()) {
                if (!hdrWarned) { hdrWarned = true; logf("vtx: setupOutput failed (sps %zu pps %zu)", sps.size(), pps.size()); }
                au.clear(); return;
            }
        }
        long long wn = nowMs();
        if (!g_tsT0Ms.load()) g_tsT0Ms = wn;
        if (!hasTs) { basePts = (wn - g_tsT0Ms.load()) * 90; lastRtpTs = rtpTs; hasTs = true; started = false; }
        long long d = (long long)(int32_t)(rtpTs - lastRtpTs);
        basePts += d;
        lastRtpTs = rtpTs;
        if (!started) { started = true; }
        long long w90 = (wn - g_tsT0Ms.load()) * 90;
        if (basePts > w90 + 45000 || basePts < w90 - 45000) basePts = w90;   /* 偏超 0.5s 拉回墙钟 */
        long long nw = nowMs();
        if (nw - lastSyncLog > 5000) {
            lastSyncLog = nw;
            logf("vtx: sync v=%.2f a=%.2f lag=%.2f", basePts / 90000.0, aPtsWall(),
                 (double)(nw * 90 - basePts) / 90000.0);
        }

        std::lock_guard<std::mutex> lk(mout);
        if (!oc || !st) { au.clear(); return; }
        AVPacket *pk = av_packet_alloc();
        if (!pk) { au.clear(); return; }
        if (av_new_packet(pk, (int)au.size()) < 0) { av_packet_free(&pk); au.clear(); return; }
        memcpy(pk->data, au.data(), au.size());
        pk->pts = basePts;
        pk->dts = basePts;
        pk->stream_index = st->index;
        for (size_t i = 0; i + 4 < au.size(); i++) {
            if (au[i] == 0 && au[i+1] == 0 && au[i+2] == 0 && au[i+3] == 1) {
                int nt = au[i+4] & 0x1f;
                if (nt == 5) { pk->flags |= AV_PKT_FLAG_KEY; break; }
                if (nt == 1) break;
            }
        }
        av_packet_rescale_ts(pk, AVRational{1, 90000}, st->time_base);
        if (av_write_frame(oc, pk) < 0) nbad++;
        else {
            nfr++; firstFrame = true;
            if (!g_tsStartMs.load()) g_tsStartMs = nowMs();
        }
        if (oc->pb) avio_flush(oc->pb);   /* 关键：视频包立即出网，否则囤在 32KB AVIO 缓冲里等音频触发 flush，造成数秒延迟 */
        av_packet_free(&pk);
        au.clear();
    }
};

static VideoRx *gVrx = nullptr;
static std::mutex g_vrxUse;   /* 保护 gVrx 取用与销毁，避免 ALSA 回调 use-after-free */
static std::atomic<int> g_vplaying{0};   /* 视频真的在播（首帧已出且 Kodi 已打开） */

static bool uvcPresent() { return !findUvc().empty(); }
static int         g_vpeer_port = 0;
static std::string g_vpeer_ip;

/* 从原始报文里挖 m=video 的端口和 c= 地址（pjsua2 不暴露 SDP） */
static void parseSdpVideo(pjsip_rx_data *rdata) {
    std::string txt((const char *)rdata->msg_info.msg_buf, (size_t)rdata->msg_info.len);
    size_t pv = txt.find("m=video ");
    if (pv == std::string::npos) { logf("sdp: peer sdp without m=video"); return; }
    int port = atoi(txt.c_str() + pv + 8);
    std::string ip;
    size_t c = txt.find("c=IN IP4 ");
    if (c != std::string::npos) {
        size_t e = txt.find_first_of("\r\n", c);
        if (e != std::string::npos) ip = txt.substr(c + 9, e - c - 9);
    }
    /* a=fmtp:96 ... sprop-parameter-sets=<sps>,<pps> */
    size_t sp = txt.find("sprop-parameter-sets=");
    if (sp != std::string::npos) {
        size_t b = sp + 21;
        size_t e = txt.find_first_of("\r\n;", b);
        std::string v = txt.substr(b, e == std::string::npos ? std::string::npos : e - b);
        size_t comma = v.find(',');
        if (comma != std::string::npos) {
            std::vector<unsigned char> a1, a2;
            b64dec(v.substr(0, comma), a1);
            b64dec(v.substr(comma + 1), a2);
            if (!a1.empty() && !a2.empty() && (a1[0] & 0x1f) == 7 && (a2[0] & 0x1f) == 8) {
                g_sdpSps = a1; g_sdpPps = a2;
                logf("sdp: sprop sps %zu pps %zu", a1.size(), a2.size());
            }
        }
    }
    if (port > 0) {
        g_vpeer_port = port;
        g_vpeer_ip = ip;
        logf("sdp: peer video %s:%d", ip.c_str(), port);
    } else {
        g_vpeer_port = 0;
        logf("sdp: peer rejected video (port=0)");
    }
}

static pj_bool_t vmodOnRxResponse(pjsip_rx_data *rdata) {
    if (!rdata || !rdata->msg_info.msg) return PJ_FALSE;
    if (rdata->msg_info.msg->type != PJSIP_RESPONSE_MSG) return PJ_FALSE;
    if ((int)rdata->msg_info.msg->line.status.code != 200) return PJ_FALSE;
    parseSdpVideo(rdata);
    return PJ_FALSE;
}

static pj_bool_t vmodOnRxRequest(pjsip_rx_data *rdata) {
    if (!rdata || !rdata->msg_info.msg) return PJ_FALSE;
    if (rdata->msg_info.msg->type != PJSIP_REQUEST_MSG) return PJ_FALSE;
    if (pj_strcmp2(&rdata->msg_info.msg->line.req.method.name, "INVITE") != 0) return PJ_FALSE;
    parseSdpVideo(rdata);
    return PJ_FALSE;
}

static pjsip_module g_vmod;
static void vmodInit() {
    memset(&g_vmod, 0, sizeof(g_vmod));
    g_vmod.name = pj_str((char *)"mod-sipvideo");
    g_vmod.id = -1;
    g_vmod.priority = PJSIP_MOD_PRIORITY_APPLICATION;
    g_vmod.on_rx_request = &vmodOnRxRequest;
    g_vmod.on_rx_response = &vmodOnRxResponse;
    pjsip_endpt_register_module(pjsua_get_pjsip_endpt(), &g_vmod);
    logf("sdp: video module registered");
}

class AlsaPort : public AudioMediaPort {
public:
    int rate = 16000, ch = 1;
    snd_pcm_t *po = nullptr, *pi = nullptr;
    std::thread to, ti;
    std::atomic<bool> runO{false}, runI{false};
    std::mutex mo; std::condition_variable co;
    std::deque<std::vector<unsigned char> > qo;
    size_t qoBytes = 0, qoMax = 6400;
    std::mutex mi;
    std::deque<std::vector<unsigned char> > qi;
    size_t qiBytes = 0, qiMax = 8000;
    std::atomic<unsigned long> rx{0}, tx{0}, ix{0};
    std::atomic<bool> altAudio{false};   /* true 时禁止 PCM 走 ALSA（视频通话用 TS 音轨） */

    void pushTone(int hz, int ms) {
        size_t n = (size_t)((long)rate * ms / 1000);
        if (n == 0) return;
        std::vector<unsigned char> b(n * ch * 2, 0);
        double ph = 0.0, step = 6.283185307179586 * hz / (double)rate;
        for (size_t i = 0; i < n; i++) {
            short v = (short)(11000.0 * sin(ph));
            ph += step; if (ph > 6.283185307179586) ph -= 6.283185307179586;
            for (int c = 0; c < ch; c++) memcpy(&b[(i * (size_t)ch + (size_t)c) * 2], &v, 2);
        }
        {
            std::lock_guard<std::mutex> lk(mo);
            qoBytes += b.size();
            qo.push_back(b);
        }
        co.notify_one();
        logf("alsa: tone queued %dHz %dms (%zu bytes)", hz, ms, b.size());
    }

    void onFrameReceived(MediaFrame &f) override {
        if (f.size == 0 || f.buf.empty()) return;
        size_t n = f.size < f.buf.size() ? f.size : f.buf.size();
        rx++;
        /* 视频通话时 Kodi 独占声卡，PCM 必须改走 TS 里的 MP2 音轨（altAudio=true） */
        {
            std::lock_guard<std::mutex> vg(g_vrxUse);
            if (gVrx && gVrx->run && gVrx->outReady && altAudio) {
                gVrx->pushAudio(f.buf.data(), n, rate);
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lk(mo);
            while (!qo.empty() && qoBytes + n > qoMax) {   /* 丢旧帧，控延迟 */
                qoBytes -= qo.front().size();
                qo.pop_front();
            }
            qo.push_back(std::vector<unsigned char>(f.buf.begin(), f.buf.begin() + n));
            qoBytes += n;
        }
        co.notify_one();
    }

    void onFrameRequested(MediaFrame &f) override {
        f.type = PJMEDIA_FRAME_TYPE_AUDIO;
        f.buf.assign(f.size, 0);
        if (f.size == 0) return;
        std::lock_guard<std::mutex> lk(mi);
        size_t need = f.size, off = 0;
        while (need > 0 && !qi.empty()) {
            std::vector<unsigned char> &b = qi.front();
            size_t take = b.size() < need ? b.size() : need;
            memcpy(&f.buf[off], b.data(), take);
            off += take; need -= take; qiBytes -= take;
            if (take == b.size()) qi.pop_front();
            else b.erase(b.begin(), b.begin() + take);
        }
        ix++;
    }

    unsigned actRate = 16000;
    snd_pcm_uframes_t actPer = 320, actBuf = 3200;

    static bool openPcm(snd_pcm_t **p, const char *dev, bool out, int r, int c,
                        unsigned *arate, snd_pcm_uframes_t *aper, snd_pcm_uframes_t *abuf) {
        if (snd_pcm_open(p, dev, out ? SND_PCM_STREAM_PLAYBACK : SND_PCM_STREAM_CAPTURE, 0) < 0)
            return false;
        snd_pcm_hw_params_t *hw = nullptr;
        snd_pcm_hw_params_alloca(&hw);
        if (snd_pcm_hw_params_any(*p, hw) < 0) return false;
        snd_pcm_hw_params_set_access(*p, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
        snd_pcm_hw_params_set_format(*p, hw, SND_PCM_FORMAT_S16_LE);
        snd_pcm_hw_params_set_channels(*p, hw, c);
        unsigned rr = r;
        snd_pcm_hw_params_set_rate_near(*p, hw, &rr, 0);
        snd_pcm_uframes_t bsz = r / 5, per = r / 50;    /* 200ms 缓冲 / 20ms 周期 */
        snd_pcm_hw_params_set_buffer_size_near(*p, hw, &bsz);
        snd_pcm_hw_params_set_period_size_near(*p, hw, &per, 0);
        if (snd_pcm_hw_params(*p, hw) < 0) { snd_pcm_close(*p); *p = nullptr; return false; }
        { unsigned rr2 = 0; snd_pcm_hw_params_get_rate(hw, &rr2, 0); *arate = rr2; }
        snd_pcm_hw_params_get_period_size(hw, aper, 0);
        snd_pcm_hw_params_get_buffer_size(hw, abuf);
        /* start_threshold 设成一个周期：写满 20ms 就启动 DMA，不等整个 buffer */
        snd_pcm_sw_params_t *sw = nullptr;
        snd_pcm_sw_params_alloca(&sw);
        if (snd_pcm_sw_params_current(*p, sw) == 0) {
            snd_pcm_sw_params_set_start_threshold(*p, sw, per);
            snd_pcm_sw_params_set_avail_min(*p, sw, per);
            snd_pcm_sw_params(*p, sw);
        }
        snd_pcm_prepare(*p);
        return true;
    }

    bool open(const std::string &outDev, const std::string &inDev) {
        close();
        int orate = rate;
        if (!outDev.empty()) {
            if (!openPcm(&po, outDev.c_str(), true, rate, ch, &actRate, &actPer, &actBuf)) {
                logf("alsa: open out %s failed", outDev.c_str());
                return false;
            }
            rate = orate;
            runO = true;
            to = std::thread([this] { outLoop(); });
        }
        if (!inDev.empty() && openPcm(&pi, inDev.c_str(), false, rate, ch, &actRate, &actPer, &actBuf)) {
            runI = true;
            ti = std::thread([this] { inLoop(); });
        }
        logf("alsa: opened out=%s in=%s rate=%u period=%lu buffer=%lu",
             outDev.empty() ? "-" : outDev.c_str(), inDev.empty() ? "-" : inDev.c_str(),
             actRate, (unsigned long)actPer, (unsigned long)actBuf);
        return po != nullptr;
    }

    void close() {
        runO = false; runI = false; co.notify_all();
        if (po) snd_pcm_drop(po);
        if (pi) snd_pcm_drop(pi);
        if (to.joinable()) to.join();
        if (ti.joinable()) ti.join();
        if (po) { snd_pcm_close(po); po = nullptr; }
        if (pi) { snd_pcm_close(pi); pi = nullptr; }
        { std::lock_guard<std::mutex> l(mo); qo.clear(); qoBytes = 0; }
        { std::lock_guard<std::mutex> l(mi); qi.clear(); qiBytes = 0; }
    }

    void outLoop() {
        size_t fb = (size_t)ch * 2;                 /* 每帧字节数 */
        std::vector<unsigned char> out;
        while (runO) {
            snd_pcm_sframes_t avail = snd_pcm_avail_update(po);
            if (avail < 0) {
                if (tx < 5) logf("alsa: avail err %ld (%s)", (long)avail, snd_strerror((int)avail));
                snd_pcm_recover(po, (int)avail, 1);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (avail == 0) {                        /* 缓冲已满，等播放消耗 */
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            size_t want = (size_t)avail;
            if (actBuf && want > actBuf) want = actBuf;
            out.assign(want * fb, 0);                /* 默认静音填满 */
            size_t filled = 0;
            {
                std::lock_guard<std::mutex> lk(mo);
                while (filled < want && !qo.empty()) {
                    std::vector<unsigned char> &b = qo.front();
                    size_t can = b.size() / fb;
                    size_t need = want - filled;
                    size_t take = can < need ? can : need;
                    memcpy(&out[filled * fb], b.data(), take * fb);
                    filled += take;
                    qoBytes -= take * fb;
                    if (take == can) qo.pop_front();
                    else b.erase(b.begin(), b.begin() + take * fb);
                }
            }
            snd_pcm_sframes_t n = snd_pcm_writei(po, out.data(), (snd_pcm_uframes_t)want);
            tx++;
            if (n < 0) {
                if (tx < 5) logf("alsa: writei err %ld (%s)", (long)n, snd_strerror((int)n));
                snd_pcm_recover(po, (int)n, 1);
            }
            if ((tx % 500) == 0) {
                snd_pcm_sframes_t dly = 0;
                if (snd_pcm_delay(po, &dly) != 0) dly = -1;
                logf("alsa: tx=%lu rx=%lu ix=%lu q=%zu delay=%ld st=%d",
                     tx.load(), rx.load(), ix.load(), qoBytes, (long)dly, (int)snd_pcm_state(po));
            }
        }
    }

    void inLoop() {
        size_t chunk = (size_t)rate / 50 * ch * 2;
        std::vector<unsigned char> buf(chunk);
        while (runI) {
            snd_pcm_sframes_t n = snd_pcm_readi(pi, buf.data(), (snd_pcm_uframes_t)(chunk / (ch * 2)));
            if (n < 0) { snd_pcm_recover(pi, (int)n, 1); continue; }
            if (n == 0) continue;
            size_t bytes = (size_t)n * ch * 2;
            std::lock_guard<std::mutex> lk(mi);
            if (qiBytes + bytes > qiMax) { qi.clear(); qiBytes = 0; }
            qi.push_back(std::vector<unsigned char>(buf.begin(), buf.begin() + bytes));
            qiBytes += bytes;
        }
    }
};
static AlsaPort *gAlsa = nullptr;

class MyCall : public Call {
public:
    explicit MyCall(Account &acc, int cid = PJSUA_INVALID_ID) : Call(acc, cid) {}
    void onCallState(OnCallStateParam &prm) override;
    void onCallMediaState(OnCallMediaStateParam &prm) override;
    void onCallSdpCreated(OnCallSdpCreatedParam &prm) override;
};

class MyAccount : public Account {
public:
    MyAccount() : Account() {}
    void onRegState(OnRegStateParam &prm) override;
    void onIncomingCall(OnIncomingCallParam &prm) override;
    void onInstantMessage(OnInstantMessageParam &prm) override;
    void onInstantMessageStatus(OnInstantMessageStatusParam &prm) override;
    MyCall *call = nullptr;
};

/* 叠加层：把当前状态画到 fb0 */
static void drawOverlay(const std::string &title, const std::string &line1, const std::string &line2) {
    /* Kodi 常驻时由插件窗口显示通话界面，这里再写 fb0 会盖住电视画面 */
    if (!cfg.kodiStop) return;
    if (!fb.openDev()) return;
    fb.clear(0x101418);
    fb.textCenter(fb.height() / 3, title, 6, 0xFFFFFF);
    if (!line1.empty()) fb.textCenter(fb.height() / 3 + 110, line1, 4, 0xC8D0D8);
    if (!line2.empty()) fb.textCenter(fb.height() / 3 + 180, line2, 3, 0x8FA0B0);
}

static void drawIdle() {
    drawOverlay("SIP " + cfg.user, "IDLE / READY", "");
}

/* 声明供 Fb 使用 */
static void doAnswer();
static void doHangup(int sc);
static void catchupLoop();

/* ---------------- 呼叫/状态实现 */
static void startVideoAsync() {
    std::thread([] {
        { std::lock_guard<std::mutex> vg(g_vrxUse); if (!gVrx) gVrx = new VideoRx(); }
        if (gAlsa) gVrx->aRate = gAlsa->rate;
        const char *dump = getenv("SIP_VIDEO_DUMP");
        bool isFile = (dump && *dump);
        std::string url = isFile ? std::string(dump) : std::string("udp://127.0.0.1:5104?pkt_size=1316");
        if (!gVrx->open(cfg.videoPort, url)) {
            logf("video: rx open fail port=%d", cfg.videoPort);
            delete gVrx; gVrx = nullptr;
            return;
        }
        logf("video: rx started %d <- peer %s:%d", cfg.videoPort, g_vpeer_ip.c_str(), g_vpeer_port);
        /* 等远端首帧（SPS/PPS/IDR 到齐），拿到再让 Kodi 打开，避免硬解吃不到参数集 */
        for (int i = 0; i < 300 && !gVrx->firstFrame; i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!gVrx || !gVrx->firstFrame) {
            logf("video: no inbound frame in 15s, stay audio-only");
            {
                std::lock_guard<std::mutex> vg(g_vrxUse);
                if (gVrx) { gVrx->stop(); delete gVrx; gVrx = nullptr; }
            }
            if (gAlsa) gAlsa->altAudio = false;
            return;
        }
        if (gAlsa) gAlsa->altAudio = false;     /* 声音仍由本地 ALSA 直出，延迟最低 */
        if (!isFile) {
            amcodecOff();
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            kodiRpc("Player.Open", "{\"item\":{\"file\":\"udp://@:5104?fifo_size=4096&overrun_nonfatal=1\"}}");
        }
        g_vplaying = 1;
        logf("video: kodi player open (audio via alsa)");
        if (!isFile) {
            if (g_catchupRun.exchange(1) == 0) std::thread(catchupLoop).detach();
        }
    }).detach();
}

/* Kodi 打开 UDP 流时会先在初始化（1.7s 解复用 + 2.5s 渲染器/着色器）期间把数据堆在
   接收缓冲里，播放一开始就落后约 4s。这里闭环测量落后量，用 Player.SetSpeed 临时
   提速把这段缓冲吃掉，追平后回到 1x。 */
static void catchupLoop() {
    for (int i = 0; i < 60; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (!g_catchupRun.load()) return;
        long long st0 = g_tsStartMs.load();
        if (!st0) continue;
        std::string r = kodiRpc2("Player.GetProperties",
            "{\"playerid\":1,\"properties\":[\"time\",\"speed\"]}");
        if (r.find("\"time\"") == std::string::npos) continue;
        double pos = 0; int spd = 1;
        size_t h = r.find("\"hours\"");   if (h != std::string::npos) pos += atoi(r.c_str() + r.find(':', h) + 1) * 3600.0;
        size_t m = r.find("\"minutes\""); if (m != std::string::npos) pos += atoi(r.c_str() + r.find(':', m) + 1) * 60.0;
        size_t sc = r.find("\"seconds\""); if (sc != std::string::npos) pos += atoi(r.c_str() + r.find(':', sc) + 1);
        size_t ms = r.find("\"milliseconds\""); if (ms != std::string::npos) pos += atoi(r.c_str() + r.find(':', ms) + 1) / 1000.0;
        size_t sp = r.find("\"speed\""); if (sp != std::string::npos) spd = (int)(atof(r.c_str() + r.find(':', sp) + 1) + 0.5);
        double lag = nowMs() / 1000.0 - (st0 / 1000.0 + pos);
        logf("catchup: pos=%.1f lag=%.2f speed=%d", pos, lag, spd);
        if (lag > 0.8 && spd <= 1) {
            kodiRpc("Player.SetSpeed", "{\"playerid\":1,\"speed\":1.5}");
        } else if (lag < 0.3 && spd > 1) {
            kodiRpc("Player.SetSpeed", "{\"playerid\":1,\"speed\":1.0}");
            logf("catchup: done lag=%.2f", lag);
            g_catchupRun = 0;
            return;
        }
    }
    g_catchupRun = 0;
}

static void stopVideoAsync() {
    g_vstopBusy.store(1);
    std::thread([] {
        logf("vstop: enter");
        kodiRpc("Player.Stop", "{\"playerid\":0}");
        kodiRpc("Input.ExecuteAction", "{\"action\":\"stop\"}");
        logf("vstop: kodi stopped");
        amcodecRestore();
        logf("vstop: amcodec restored");
        if (gAlsa) gAlsa->altAudio = false;
        g_vplaying = 0;
        g_catchupRun = 0;
        g_tsStartMs = 0;
        g_throttleUntilMs = 0;
        {
            std::lock_guard<std::mutex> vg(g_vrxUse);
            if (gVrx) { gVrx->stop(); delete gVrx; gVrx = nullptr; }
        }
        logf("video: stopped");
        g_vstopBusy.store(0);
    }).detach();
}

void MyCall::onCallSdpCreated(OnCallSdpCreatedParam &prm) {
    if (!cfg.video) return;
    std::string &sdp = prm.sdp.wholeSdp;
    bool cam = uvcPresent();
    const char *dir = cam ? "sendrecv" : "recvonly";

    /* 场景 A：answer 里 pjsua 已按远端 offer 生成 m=video 0（disabled），改写整段 */
    size_t mv = sdp.find("m=video ");
    if (mv != std::string::npos) {
        size_t le = sdp.find("\r\n", mv);
        int port = atoi(sdp.c_str() + mv + 8);
        if (port > 0) return;   /* 已有可用视频段 */
        size_t segEnd = sdp.find("\r\nm=", le == std::string::npos ? mv : le);
        if (segEnd == std::string::npos) segEnd = sdp.size(); else segEnd += 2;
        char rep[600];
        std::string c;
        size_t p = sdp.find("c=IN IP4 ");
        if (p != std::string::npos) {
            size_t e = sdp.find("\r\n", p);
            if (e != std::string::npos) c = "c=" + sdp.substr(p + 2, e - p - 2) + "\r\n";
        }
        snprintf(rep, sizeof(rep),
                 "m=video %d RTP/AVP 96\r\n%sa=rtpmap:96 H264/90000\r\n"
                 "a=fmtp:96 profile-level-id=42e01f;packetization-mode=1\r\na=%s\r\n",
                 cfg.videoPort, c.c_str(), dir);
        sdp.replace(mv, segEnd - mv, rep);
        logf("sdp: rewrite m=video 0 -> %d %s", cfg.videoPort, dir);
        return;
    }

    char sec[600];
    std::string c;
    size_t firstM = sdp.find("m=");
    bool sessC = (sdp.substr(0, firstM == std::string::npos ? sdp.size() : firstM).find("c=IN IP4 ") != std::string::npos);
    if (!sessC) {
        size_t p = sdp.find("c=IN IP4 ");
        if (p != std::string::npos) {
            size_t e = sdp.find("\r\n", p);
            if (e != std::string::npos) c = "\r\n" + sdp.substr(p, e - p);
        }
    }
    snprintf(sec, sizeof(sec),
             "m=video %d RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
             "a=fmtp:96 profile-level-id=42e01f;packetization-mode=1\r\na=%s%s\r\n",
             cfg.videoPort, dir, c.c_str());
    if (!sdp.empty() && sdp.back() != '\n') sdp += "\r\n";
    sdp += sec;
    logf("sdp: +m=video %d %s", cfg.videoPort, dir);
}

void MyCall::onCallState(OnCallStateParam &) {
    CallInfo ci = getInfo();
    std::string peer = userOf(ci.remoteUri);
    switch (ci.state) {
    case PJSIP_INV_STATE_CONFIRMED: {
        ringStopAsync();
        std::lock_guard<std::recursive_mutex> lk(gm);
        g_state = ST_INCALL;
        g_peer = peer.empty() ? g_peer : peer;
        g_call_start = time(NULL);
        logf("call: confirmed %s", g_peer.c_str());
        if (cfg.video && g_vpeer_port > 0) startVideoAsync();
        else if (cfg.video) logf("video: no inbound video (peer port=%d)", g_vpeer_port);
        drawOverlay("IN CALL", g_peer, "00:00");
        pushLine("{\"event\":\"call\",\"state\":\"incall\",\"peer\":\"" + jsonEsc(g_peer) + "\"}");
        break;
    }
    case PJSIP_INV_STATE_DISCONNECTED: {
        /* v65：本回调跑在 pjsua 事件线程，返回后 pjsua 立刻销毁本次 call 的
           媒体端口(conference 断开 alsa-ce)。历史 SEGV 就发生在这一步的并发
           上，所以回调里只做内存状态切换，其余动作全部延后到主线程。 */
        ringStopAsync();
        logf("call: disconnected %d", (int)ci.lastStatusCode);
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            g_state = ST_IDLE;
            g_peer.clear();
            g_call_start = 0;
            g_answer_at = 0;
        }
        pushLine("{\"event\":\"call\",\"state\":\"idle\"}");
        logf("disc: state idle pushed");
        if (cfg.video && g_vpeer_port > 0) stopVideoAsync();
        logf("disc: video stop requested");
        notifyCallGone(this);
        logf("disc: notifyCallGone done");
        postJob([] {
            logf("disc: cleanup start");
            std::thread([] {
                logf("disc: resume thread start");
                kodiResumePlaying();
                logf("disc: resume thread done");
            }).detach();
            notifyCallEnded();
            logf("disc: cleanup done");
            return std::string("{\"ok\":true}");
        }, 800);
        break;
    }
    default: break;
    }
}

void MyCall::onCallMediaState(OnCallMediaStateParam &) {
    CallInfo ci = getInfo();
    for (unsigned i = 0; i < ci.media.size(); ++i) {
        const CallMediaInfo &mi = ci.media[i];
        if (mi.type == PJMEDIA_TYPE_AUDIO && mi.status == PJSUA_CALL_MEDIA_ACTIVE) {
            try {
                AudioMedia *am = (AudioMedia *)getMedia(i);
                if (!am) continue;
                for (int t = 0; t < 4; ++t) {
                    try {
                        if (!gAlsa) throw Error(PJ_EINVAL, "no alsa port", "", __FILE__, __LINE__);
                        am->startTransmit(*gAlsa);
                        gAlsa->startTransmit(*am);
                        logf("media: audio connected slot=%d (try%d)", i, t);
                        break;
                    } catch (Error &e) {
                        logf("media: audio connect retry%d %s", t, e.info().c_str());
                        std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    }
                }
            } catch (Error &e) {
                logf("media: audio connect failed: %s", e.info().c_str());
            }
        } else if (mi.type == PJMEDIA_TYPE_VIDEO) {
            logf("media: video status=%d win=%d", (int)mi.status, mi.videoIncomingWindowId);
        }
    }
}

void MyAccount::onRegState(OnRegStateParam &) {
    AccountInfo ai = getInfo();
    {
        std::lock_guard<std::recursive_mutex> lk(gm);
        g_registered = ai.regIsActive;
        g_reg_reason = ai.regStatusText;
        if (g_registered) g_offline_notified = false;
    }
    logf("reg: active=%d code=%d %s", (int)ai.regIsActive, (int)ai.regStatus, ai.regStatusText.c_str());
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"reg\",\"registered\":%s,\"code\":%d,\"reason\":\"%s\"}",
             ai.regIsActive ? "true" : "false", (int)ai.regStatus, jsonEsc(ai.regStatusText).c_str());
    pushLine(buf);
    if (!ai.regIsActive && !g_offline_notified) {
        g_offline_notified = true;
        pushLine("{\"event\":\"offline\"}");
        logf("reg: OFFLINE (will show notice)");
    }
}

void MyAccount::onIncomingCall(OnIncomingCallParam &prm) {
    MyCall *c = new MyCall(*this, prm.callId);
    CallInfo ci = c->getInfo();
    std::string peer = userOf(ci.remoteUri);
    {
        std::lock_guard<std::recursive_mutex> lk(gm);
        if (call) { try { call->hangup(CallOpParam()); } catch (...) {} delete call; }
        call = c;
        g_state = ST_RINGING;
        g_peer = peer;
        g_call_start = 0;
        g_answer_at = nowSec() + cfg.autoanswerMs / 1000.0;
    }
    logf("call: incoming from %s, auto answer in %d ms", peer.c_str(), cfg.autoanswerMs);
    pushLine("{\"event\":\"incoming\",\"peer\":\"" + jsonEsc(peer) + "\"}");
    kodiStopAsync();                       // 让出画面/声卡
    ringStartAsync();
    drawOverlay("INCOMING", peer, "AUTO ANSWER 5s");
}

void MyAccount::onInstantMessage(OnInstantMessageParam &prm) {
    std::string ct = prm.contentType;
    std::transform(ct.begin(), ct.end(), ct.begin(), ::tolower);
    std::string from = userOf(prm.fromUri);
    if (ct.find("imdn") != std::string::npos || ct.find("iscomposing") != std::string::npos) {
        logf("im: ignore %s from %s (200 OK)", ct.c_str(), from.c_str());
        return;                            // 返回即 200
    }
    if (ct.find("text/plain") == std::string::npos) {
        logf("im: drop unsupported %s from %s", ct.c_str(), from.c_str());
        return;
    }
    std::string body = prm.msgBody;
    logf("im: recv from %s len=%u", from.c_str(), (unsigned)body.size());
    /* 落盘 */
    {
        std::ofstream f(MSG_FILE, std::ios::app);
        if (f) f << "{\"dir\":\"in\",\"peer\":\"" << jsonEsc(from) << "\",\"text\":\""
                 << jsonEsc(body) << "\",\"ts\":" << (long)time(NULL) << "}\n";
    }
    pushLine("{\"event\":\"sms\",\"dir\":\"in\",\"peer\":\"" + jsonEsc(from) +
             "\",\"text\":\"" + jsonEsc(body) + "\"}");
}

void MyAccount::onInstantMessageStatus(OnInstantMessageStatusParam &prm) {
    logf("im: send to %s -> %d %s", prm.toUri.c_str(), (int)prm.code, prm.reason.c_str());
    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"event\":\"sms_status\",\"to\":\"%s\",\"code\":%d,\"reason\":\"%s\"}",
             jsonEsc(prm.toUri).c_str(), (int)prm.code, jsonEsc(prm.reason).c_str());
    pushLine(buf);
}

/* ------------------------------------------------------------------ 应用主体 */
class SipApp {
public:
    Endpoint ep;
    MyAccount *acc = nullptr;
    AccountConfig acfg;
    std::string camDev;
    std::string camN;
    bool running = false;

    void start() {
        ep.libCreate();
        vmodInit();
        pj_log_set_log_func(&pjLogToFile);
        EpConfig ec;
        ec.uaConfig.userAgent = "SIPClient-CE/3.0";
        ec.uaConfig.maxCalls = 4;
        /* pjsua 自带媒体线程：threadCnt=0 时 RTP 收包与声卡 DMA 都饿死
           （实测 pcm0p XRUN、Recv-Q 积压），必须给 pjsua 独立线程。
           PJ_DEBUG=0 已消除 grp_lock owner 断言 */
        ec.uaConfig.threadCnt = 2;
        ec.uaConfig.mainThreadOnly = false;
        ec.logConfig.level = cfg.logLevel;
        ec.logConfig.consoleLevel = cfg.logLevel;
        ec.medConfig.sndClockRate = 16000;  // 与 pjsua 默认一致，8k 在 HDMI 上不兼容
        ec.medConfig.clockRate = 16000;
        ec.medConfig.ecTailLen = 200;
        ec.medConfig.noVad = false;
        ep.libInit(ec);

        TransportConfig tc;
        tc.port = cfg.sipPort;
        tc.portRange = 0;
        if (cfg.transport == "tcp") ep.transportCreate(PJSIP_TRANSPORT_TCP, tc);
        else ep.transportCreate(PJSIP_TRANSPORT_UDP, tc);

        ep.libStart();
        logf("pjsip: started, local sip port %d/%s", cfg.sipPort, cfg.transport.c_str());

        setCodecs();
        setupAudio();
        setupVideo();
        makeTones();

        AccountConfig &ac = acfg;
        ac.idUri = "sip:" + cfg.user + "@" + cfg.server;
        ac.regConfig.registrarUri = "sip:" + cfg.server + ":" + std::to_string(cfg.port);
        ac.regConfig.registerOnAdd = true;
        ac.regConfig.timeoutSec = 300;
        ac.regConfig.retryIntervalSec = 15;
        ac.regConfig.firstRetryIntervalSec = 3;
        /* 会话定时器：pjsua2 默认把 min_se 填成 0，pjsip 断言 min_se>=90 会直接 abort */
        ac.callConfig.timerUse = PJSUA_SIP_TIMER_OPTIONAL;
        ac.callConfig.timerMinSESec = 90;
        ac.callConfig.timerSessExpiresSec = 1800;
        ac.sipConfig.authCreds.push_back(AuthCredInfo("digest", "*", cfg.user, 0, cfg.pass));
        ac.sipConfig.proxies.push_back("sip:" + cfg.server + ":" + std::to_string(cfg.port) + ";lr");
        /* 固定 RTP 端口：对称 RTP 下收发同端口，服务端 rtp_symmetric=yes 才通 */
        ac.mediaConfig.transportConfig.port = cfg.rtpPort;
        ac.mediaConfig.transportConfig.portRange = 0;
        ac.mediaConfig.streamKaEnabled = true;
        ac.mediaConfig.srtpUse = PJMEDIA_SRTP_DISABLED;
        ac.mediaConfig.rtcpMuxEnabled = false;
        /* 视频：不在本机窗口渲染，仅收发 */
        ac.videoConfig.autoShowIncoming = false;
        ac.videoConfig.autoTransmitOutgoing = true;

        acc = new MyAccount();
        acc->create(ac, true);
        running = true;
        logf("account: created %s -> %s", ac.idUri.c_str(), ac.regConfig.registrarUri.c_str());
    }

    void stop() {
        running = false;
        try { stopTone(); } catch (...) {}
        try { if (pRing) { delete pRing; pRing = nullptr; } } catch (...) {}
        try { if (pRingback) { delete pRingback; pRingback = nullptr; } } catch (...) {}
        try { if (acc) { acc->shutdown(); delete acc; acc = nullptr; } } catch (...) {}
        try { ep.libDestroy(); } catch (...) {}
    }

    void setCodecs() {
        const char *allow[] = {"PCMU/8000/1", "PCMA/8000/1", "G722/8000/1"};
        unsigned prio = 255;
        for (const char *c : allow) {
            try { ep.codecSetPriority(c, (pj_uint8_t)prio); } catch (Error &) {}
            prio -= 1;
        }
        try {
            CodecInfoVector2 v = ep.codecEnum2();
            for (auto &ci : v) {
                bool ok = false;
                for (const char *c : allow) if (ci.codecId == c) ok = true;
                if (!ok) { try { ep.codecSetPriority(ci.codecId, 0); } catch (Error &) {} }
            }
        } catch (Error &e) { logf("codec: enum failed %s", e.info().c_str()); }

        try {
            CodecInfoVector2 v = ep.videoCodecEnum2();
            for (auto &ci : v) {
                bool h264 = (ci.codecId.rfind("H264", 0) == 0);
                try { ep.videoCodecSetPriority(ci.codecId, h264 ? 255 : 0); } catch (Error &) {}
                logf("codec: video %s %s", ci.codecId.c_str(), h264 ? "on" : "off");
            }
        } catch (Error &e) { logf("codec: video enum failed %s", e.info().c_str()); }
    }

    void setupAudio() {
        try {
            AudDevManager &m = ep.audDevManager();
            unsigned n = m.getDevCount();
            int capId = -1, playId = -1, defId = -1;
            for (unsigned i = 0; i < n; ++i) {
                AudioDevInfo di = m.getDevInfo(i);
                logf("audio: dev %u %s drv=%s in=%d out=%d", i, di.name.c_str(), di.driver.c_str(),
                     di.inputCount, di.outputCount);
                if (defId < 0 && di.inputCount > 0 && di.outputCount > 0) defId = i;
                if (!cfg.audioIn.empty() && di.name.find(cfg.audioIn) != std::string::npos && di.inputCount > 0) capId = i;
                if (!cfg.audioOut.empty() && di.name.find(cfg.audioOut) != std::string::npos && di.outputCount > 0) playId = i;
            }
            if (playId < 0) playId = defId;
            if (capId < 0) capId = defId;
            /* 列不出设备时按名字直接找（CoreELEC 的 ALSA 只认具体 PCM） */
            if (playId < 0 || capId < 0) {
                const char *names[] = {"default", "plughw:0,1", "plughw:0,0", "hw:0,0", "hw:0,1", NULL};
                for (int k = 0; names[k]; ++k) {
                    try {
                        int id = m.lookupDev("ALSA", names[k]);
                        if (id >= 0) {
                            playId = capId = id;
                            logf("audio: by-name %s -> id=%d", names[k], id);
                            break;
                        }
                    } catch (Error &e) {
                        logf("audio: lookup %s failed %s", names[k], e.info().c_str());
                    }
                }
            }
            if (playId >= 0) m.setPlaybackDev(playId);
            if (capId >= 0) m.setCaptureDev(capId);
            logf("audio: playback=%d capture=%d", playId, capId);
        } catch (Error &e) {
            logf("audio: setup failed %s", e.info().c_str());
        }
        /* 自建 ALSA 端口接管声卡，pjsua 只留 null dev 驱动 conf tick */
        try {
            gAlsa = new AlsaPort();
            MediaFormatAudio af;
            af.clockRate = 16000;
            af.channelCount = 1;
            af.bitsPerSample = 16;
            af.frameTimeUsec = 20000;
            gAlsa->createPort("alsa-ce", af);
            ep.audDevManager().setNullDev();
            logf("audio: alsa port created, pjsua snd dev = null");
        } catch (Error &e) {
            logf("audio: alsa port create failed %s", e.info().c_str());
        } catch (Error &e) {
            logf("audio: setup failed %s", e.info().c_str());
        }
    }

    void setupVideo() {
        if (!cfg.video) { logf("video: disabled by config"); return; }
        camDev = findUvc();
        camN = camName(camDev);
        logf("video: uvc=%s name=%s", camDev.empty() ? "(none)" : camDev.c_str(), camN.c_str());
    }

    bool cameraPresent() { return cfg.video && !findUvc().empty(); }

    /* ---------------- 铃声 ---------------- */
    AudioMediaPlayer *pRing = nullptr;
    AudioMediaPlayer *pRingback = nullptr;
    AudioMediaPlayer *pActiveTone = nullptr;
    std::string ringPath, ringbackPath;

    void makeTones() {
        ringPath = HOME_DIR + "/ring.wav";
        ringbackPath = HOME_DIR + "/ringback.wav";
        mkTone(ringPath, 60, 440, 480, 1.0, 3.0);       /* 来电：响 1s 静 2s */
        mkTone(ringbackPath, 90, 450, 0, 1.0, 5.0);     /* 回铃：响 1s 静 4s */
        logf("tone: wav ready");
    }

    void toneThreadRegister() {
        try { ep.libRegisterThread("tone"); } catch (...) {}
    }

    AudioMediaPlayer *tonePlayerFor(const std::string &path) {
        if (!ringbackPath.empty() && path == ringbackPath) {
            if (!pRingback) {
                pRingback = new AudioMediaPlayer();
                pRingback->createPlayer(ringbackPath, 0);
            }
            return pRingback;
        }
        if (!pRing) {
            pRing = new AudioMediaPlayer();
            pRing->createPlayer(ringPath, 0);
        }
        return pRing;
    }

    /* 播放器只建一次、永不销毁：跨线程 delete pjmedia port 会 ABRT */
    void startTone(const std::string &path) {
        toneThreadRegister();
        stopTone();
        if (path.empty()) return;
        for (int i = 0; i < 6; ++i) {
            try {
                AudioMediaPlayer *p = tonePlayerFor(path);
                if (!gAlsa) throw Error(PJ_EINVAL, "no alsa port", "", __FILE__, __LINE__);
                p->startTransmit(*gAlsa);
                {
                    std::lock_guard<std::mutex> lk(tone_mtx);
                    pActiveTone = p;
                }
                logf("tone: play %s (try%d)", path.c_str(), i);
                return;
            } catch (Error &e) {
                logf("tone: play retry%d %s", i, e.info().c_str());
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            }
        }
    }

    void stopTone() {
        AudioMediaPlayer *p = nullptr;
        {
            std::lock_guard<std::mutex> lk(tone_mtx);
            p = pActiveTone;
            pActiveTone = nullptr;
        }
        if (!p) return;
        toneThreadRegister();
        try { if (gAlsa) p->stopTransmit(*gAlsa); } catch (...) {}
        logf("tone: stop");
    }

    void stopToneAsync() {
        postJob([this] { stopTone(); return std::string("{\"ok\":true}"); });
    }

    void onCallEnded() {
        /* v65：call 媒体此时已销毁，再 stopTransmit 会踩已释放的 conf 端口。
           只清引用，不碰 pjmedia。 */
        {
            std::lock_guard<std::mutex> lk(tone_mtx);
            pActiveTone = nullptr;
        }
        releaseAudioDevAsync();
        kodiStartAsync();
        drawIdle();
        pushLine("{\"event\":\"call\",\"state\":\"idle\"}");
    }

    /* 拨号 */
    /* ——— ALSA 设备由 pjsua 独占：通话结束必须交还，否则 Kodi 放不出声 ——— */
    bool audioHeld = false;

    int pickDev(bool out) {
        const std::string &want = out ? cfg.audioOut : cfg.audioIn;
        int fallback = -1;
        try {
            AudioDevInfoVector2 v = ep.audDevManager().enumDev2();
            for (unsigned i = 0; i < v.size(); ++i) {
                bool ok = out ? (v[i].outputCount > 0) : (v[i].inputCount > 0);
                if (!ok) continue;
                if (fallback < 0) fallback = (int)i;
                if (!want.empty() && v[i].name.find(want) != std::string::npos) return (int)i;
            }
        } catch (...) {}
        return fallback;
    }

    void acquireAudioDev() {
        if (audioHeld) return;
        toneThreadRegister();
        std::string o = cfg.audioOut.empty() ? std::string("default") : cfg.audioOut;
        std::string in = cfg.audioIn;
        for (int i = 0; i < 24; ++i) {
            if (gAlsa && gAlsa->open(o, in)) {
                audioHeld = true;
                logf("audio: acquired alsa out=%s in=%s try=%d", o.c_str(), in.empty() ? "-" : in.c_str(), i);
                return;
            }
            logf("audio: acquire retry%d out=%s", i, o.c_str());
            if (i == 2 || i == 8 || i == 14)
                kodiRpc("Input.ExecuteAction", "{\"action\":\"stop\"}");
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        logf("audio: acquire FAILED 24 tries, call will be silent");
    }

    void releaseAudioDevAsync() {
        postJob([this] {
            {
                std::lock_guard<std::recursive_mutex> lk(gm);
                if (g_state != ST_IDLE) return std::string("{\"ok\":true}");
            }
            if (!audioHeld) return std::string("{\"ok\":true}");
            try {
                if (gAlsa) gAlsa->close();
                audioHeld = false;
                logf("audio: released");
            } catch (Error &e) { logf("audio: release failed %s", e.info().c_str()); }
            return std::string("{\"ok\":true}");
        }, 1200);
    }

    bool dial(const std::string &num) {
        if (!acc) return false;
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            if (g_state != ST_IDLE) return false;
        }
        kodiYieldForCall();
        acquireAudioDev();
        try {
            MyCall *c = new MyCall(*acc);
            logf("dial: call object created");
            bool cam = cameraPresent();
            CallOpParam prm(true);
            prm.opt.audioCount = 1;
            prm.opt.videoCount = cam ? 1 : 0;
            if (cam && !camN.empty()) {
                try {
                    int id = ep.vidDevManager().lookupDev("", camN);
                    if (id >= 0) {
                        acfg.videoConfig.defaultCaptureDevice = id;
                        acc->modify(acfg);
                        logf("video: capture dev id=%d", id);
                    }
                } catch (Error &e) { logf("video: lookupDev %s", e.info().c_str()); }
            }
            std::string uri = "sip:" + num + "@" + cfg.server + ":" + std::to_string(cfg.port);
            startTone(ringbackPath);
            c->makeCall(uri, prm);
            {
                std::lock_guard<std::recursive_mutex> lk(gm);
                acc->call = c;
                g_state = ST_DIALING;
                g_peer = num;
            }
            logf("call: dial %s video=%d", uri.c_str(), cam ? 1 : 0);
            pushLine("{\"event\":\"call\",\"state\":\"dialing\",\"peer\":\"" + jsonEsc(num) + "\"}");
            drawOverlay("CALLING", num, cam ? "VIDEO" : "VOICE");
            return true;
        } catch (Error &e) {
            logf("call: dial failed %s", e.info().c_str());
            stopTone();
            kodiStartAsync();
            return false;
        }
    }

    void answer() {
        acquireAudioDev();
        Call *c = NULL;
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            if (!acc || !acc->call || g_state != ST_RINGING) return;
            c = acc->call;
        }
        /* 不能在持锁时调 pjsua：其回调可能在同线程重入 gm 造成死锁 */
        try {
            CallOpParam prm;
            prm.statusCode = PJSIP_SC_OK;
            c->answer(prm);
            std::lock_guard<std::recursive_mutex> lk(gm);
            g_state = ST_INCALL;
            g_call_start = time(NULL);
            logf("call: answered");
            stopToneAsync();
        } catch (Error &e) { logf("call: answer failed %s", e.info().c_str()); }
    }

    void hangup() {
        Call *c = NULL;
        CallState st = ST_IDLE;
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            if (!acc || !acc->call) return;
            c = acc->call;
            st = g_state;
        }
        try {
            CallOpParam prm;
            prm.statusCode = (st == ST_RINGING) ? PJSIP_SC_DECLINE : PJSIP_SC_OK;
            c->hangup(prm);
            logf("call: hangup sent");
        } catch (Error &e) { logf("call: hangup failed %s", e.info().c_str()); }
    }

    void dtmf(const std::string &digits) {
        Call *c = NULL;
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            if (!acc || !acc->call) return;
            c = acc->call;
        }
        try {
            CallSendDtmfParam p;
            p.method = PJSUA_DTMF_METHOD_RFC2833;
            p.digits = digits;
            c->sendDtmf(p);
            logf("dtmf: %s", digits.c_str());
        } catch (Error &e) { logf("dtmf: failed %s", e.info().c_str()); }
    }

    /* 短信: 只发 text/plain */
    bool smsSend(const std::string &to, const std::string &text) {
        if (!acc) return false;
        try {
            pj_str_t pto, pmime, pbody;
            std::string uri = to;
            if (uri.find("sip:") != 0) uri = "sip:" + to + "@" + cfg.server;
            pj_cstr(&pto, uri.c_str());
            pj_cstr(&pmime, "text/plain");
            pj_cstr(&pbody, text.c_str());
            pj_status_t st = pjsua_im_send(acc->getId(), &pto, &pmime, &pbody, NULL, NULL);
            logf("im: send to %s st=%d", uri.c_str(), (int)st);
            if (st == PJ_SUCCESS) {
                std::ofstream f(MSG_FILE, std::ios::app);
                if (f) f << "{\"dir\":\"out\",\"peer\":\"" << jsonEsc(to) << "\",\"text\":\""
                         << jsonEsc(text) << "\",\"ts\":" << (long)time(NULL) << "}\n";
            }
            return st == PJ_SUCCESS;
        } catch (Error &e) {
            logf("im: send failed %s", e.info().c_str());
            return false;
        }
    }
};

/* ------------------------------------------------------------------ 命令处理 */
static void notifyCallEnded() {
    if (app) app->onCallEnded();
}

static void ringStartAsync() {
    postJob([] {
        if (app) app->acquireAudioDev();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        if (app) app->startTone(app->ringPath);
        return std::string("{\"ok\":true}");
    }, 450);
}
static void ringStopAsync() {
    postJob([] {
        if (app) app->stopTone();
        return std::string("{\"ok\":true}");
    });
}

/* 回调返回后再释放 Call 对象，避免在自身回调里 delete */
static void notifyCallGone(pj::Call *c) {
    if (app) {
        std::lock_guard<std::recursive_mutex> lk(gm);
        if (app->acc && (pj::Call *)app->acc->call == c) app->acc->call = NULL;
    }
    postJob([c] {
        logf("call: object released");
        delete c;
        return std::string("{\"ok\":true}");
    }, 8000);
}
static void doAnswer() { if (app) app->answer(); }
static void doHangup(int) { if (app) app->hangup(); }

static std::string statusJson() {
    std::lock_guard<std::recursive_mutex> lk(gm);
    const char *st = "idle";
    if (g_state == ST_DIALING) st = "dialing";
    else if (g_state == ST_RINGING) st = "ringing";
    else if (g_state == ST_INCALL) st = "incall";
    long dur = g_call_start ? (long)(time(NULL) - g_call_start) : 0;
    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"registered\":%s,\"state\":\"%s\",\"peer\":\"%s\",\"dur\":%ld,"
             "\"camera\":%s,\"videopeer\":%d,\"vplaying\":%d,\"reg_reason\":\"%s\",\"user\":\"%s\",\"server\":\"%s\"}",
             g_registered ? "true" : "false", st, jsonEsc(g_peer).c_str(), dur,
             (app && app->cameraPresent()) ? "true" : "false",
             g_vpeer_port > 0 ? 1 : 0,
             g_vplaying.load(),
             jsonEsc(g_reg_reason).c_str(), cfg.user.c_str(), cfg.server.c_str());
    return buf;
}

static std::string handleCmdImpl(const std::string &line);

static std::string handleCmd(const std::string &line) {
    try {
        return handleCmdImpl(line);
    } catch (std::exception &e) {
        logf("ctl: exception in %s: %s", line.c_str(), e.what());
    } catch (...) {
        logf("ctl: unknown exception in %s", line.c_str());
    }
    return "{\"ok\":false,\"err\":\"internal\"}";
}

static std::string handleCmdImpl(const std::string &line) {
    std::istringstream is(line);
    std::string cmd;
    is >> cmd;
    std::string rest;
    std::getline(is, rest);
    rest = trim(rest);

    if (cmd == "status") return statusJson();
    if (cmd == "dial" && !rest.empty()) {
        logf("ctl: dial request %s", rest.c_str());
        std::string num = rest;
        return runOnMain([num] {
            bool ok = false;
            try { ok = app && app->dial(num); }
            catch (std::exception &e) { logf("ctl: dial exception %s", e.what()); }
            catch (...) { logf("ctl: dial unknown exception"); }
            return ok ? std::string("{\"ok\":true}") : std::string("{\"ok\":false,\"err\":\"dial failed\"}");
        });
    }
    if (cmd == "answer") {
        return runOnMain([] { app->answer(); return std::string("{\"ok\":true}"); });
    }
    if (cmd == "hangup") {
        return runOnMain([] { app->hangup(); return std::string("{\"ok\":true}"); });
    }
    if (cmd == "dtmf" && !rest.empty()) {
        std::string d = rest;
        return runOnMain([d] { if (app) app->dtmf(d); return std::string("{\"ok\":true}"); });
    }
    if (cmd == "sms_send") {
        size_t sp = rest.find(' ');
        if (sp == std::string::npos) return "{\"ok\":false,\"err\":\"need peer text\"}";
        std::string to = rest.substr(0, sp), text = rest.substr(sp + 1);
        return runOnMain([to, text] {
            bool ok = app && app->smsSend(to, text);
            return ok ? std::string("{\"ok\":true}") : std::string("{\"ok\":false,\"err\":\"send failed\"}");
        });
    }
    if (cmd == "sms_list") {
        int want = rest.empty() ? 30 : atoi(rest.c_str());
        std::vector<std::string> lines;
        std::ifstream f(MSG_FILE);
        std::string l;
        while (std::getline(f, l)) if (!l.empty()) lines.push_back(l);
        int start = (int)lines.size() - want;
        if (start < 0) start = 0;
        std::string out = "{\"ok\":true,\"msgs\":[";
        for (int i = start; i < (int)lines.size(); ++i) {
            if (i > start) out += ",";
            out += lines[i];
        }
        out += "]}";
        return out;
    }
    if (cmd == "vtest") {
        std::string a = rest;
        if (a == "stop") {
            {
                std::lock_guard<std::mutex> vg(g_vrxUse);
                if (gVrx) { gVrx->stop(); delete gVrx; gVrx = nullptr; }
            }
            return "{\"ok\":true}";
        }
        { std::lock_guard<std::mutex> vg(g_vrxUse); if (!gVrx) gVrx = new VideoRx(); }
        int p = a.empty() ? 5002 : atoi(a.c_str());
        bool ok = gVrx->open(p, "udp://127.0.0.1:5104?pkt_size=1316");
        return ok ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"open fail\"}";
    }
    if (cmd == "tonetest") {
        if (!gAlsa) return "{\"ok\":false,\"err\":\"no alsa port\"}";
        if (!gAlsa->po) {
            gAlsa->open(cfg.audioOut, cfg.audioIn);
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        gAlsa->pushTone(440, 3000);
        return "{\"ok\":true}";
    }
    if (cmd == "ping") return "{\"ok\":true}";
    return "{\"ok\":false,\"err\":\"unknown cmd\"}";
}

static void ctlServer() {
    unlink(SOCK_FILE.c_str());
    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { logf("ctl: socket failed %d", errno); return; }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, SOCK_FILE.c_str(), sizeof(sa.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0) { logf("ctl: bind failed %d", errno); ::close(srv); return; }
    chmod(SOCK_FILE.c_str(), 0666);
    listen(srv, 4);
    logf("ctl: listen %s", SOCK_FILE.c_str());
    while (true) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) { usleep(200000); continue; }
        {
            std::lock_guard<std::mutex> lk(cli_mtx);
            clients.push_back(c);
        }
        std::thread([c] {
            std::string buf;
            char tmp[1024];
            while (true) {
                ssize_t n = ::recv(c, tmp, sizeof(tmp), 0);
                if (n <= 0) break;
                buf.append(tmp, n);
                size_t pos;
                while ((pos = buf.find('\n')) != std::string::npos) {
                    std::string line = trim(buf.substr(0, pos));
                    buf.erase(0, pos + 1);
                    if (line.empty()) continue;
                    std::string resp = handleCmd(line);
                    resp += "\n";
                    ::send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
                }
            }
            std::lock_guard<std::mutex> lk(cli_mtx);
            clients.erase(std::remove(clients.begin(), clients.end(), c), clients.end());
            ::close(c);
        }).detach();
    }
}

/* ------------------------------------------------------------------ 定时任务 */
static void ticker() {
    Endpoint::instance().libRegisterThread("tick");
    while (true) {
        usleep(1000000);
        CallState st;
        std::string peer;
        time_t start;
        double answerAt;
        {
            std::lock_guard<std::recursive_mutex> lk(gm);
            st = g_state; peer = g_peer; start = g_call_start; answerAt = g_answer_at;
        }
        if (st == ST_RINGING && answerAt > 0 && nowSec() >= answerAt) {
            app->answer();
            continue;
        }
        if (st == ST_INCALL || st == ST_RINGING) {
            char l1[64];
            if (st == ST_INCALL && start) {
                long d = (long)(time(NULL) - start);
                snprintf(l1, sizeof(l1), "%02ld:%02ld", d / 60, d % 60);
                drawOverlay("IN CALL", peer, l1);
            } else if (st == ST_RINGING) {
                double remain = answerAt - nowSec();
                if (remain < 0) remain = 0;
                snprintf(l1, sizeof(l1), "AUTO ANSWER %.0fs", remain);
                drawOverlay("INCOMING", peer, l1);
            }
        }
    }
}

/* --------------------------------------------------------- 主线程任务泵

   所有 pjsua/pjmedia 调用（makeCall/answer/hangup/dtmf/im_send/
   声卡切换/铃声 startTransmit/delete Call）都必须在 libCreate 的线程里执行。
   从 ctl/tone/release 等外部线程直接调用会触发
   grp_lock_set_owner_thread 断言（SIGABRT）。这里统一投递到 main 执行。
*/
struct Job {
    std::function<std::string()> fn;
    std::string result;
    bool done = false;
    long long run_at = 0;
};
static std::mutex job_mtx;
static std::condition_variable job_cv;
static std::deque<std::shared_ptr<Job> > job_q;

static void postJob(std::function<std::string()> fn, long long delayMs) {
    std::shared_ptr<Job> j(new Job());
    j->fn = fn;
    j->run_at = nowMs() + delayMs;
    std::lock_guard<std::mutex> lk(job_mtx);
    job_q.push_back(j);
    job_cv.notify_all();
}

/* 投递并等结果（ctl 线程用） */
static std::string runOnMain(std::function<std::string()> fn, int timeoutMs) {
    std::shared_ptr<Job> j(new Job());
    j->fn = fn;
    j->run_at = nowMs();
    {
        std::lock_guard<std::mutex> lk(job_mtx);
        job_q.push_back(j);
        job_cv.notify_all();
    }
    std::unique_lock<std::mutex> lk(job_mtx);
    if (!job_cv.wait_for(lk, std::chrono::milliseconds(timeoutMs), [&] { return j->done; }))
        return "{\"ok\":false,\"err\":\"timeout\"}";
    return j->result;
}

static void pumpJobs() {
    if (app && app->running) {
        try { app->ep.libHandleEvents(0); } catch (...) {}
    }
    std::shared_ptr<Job> j;
    long long now = nowMs();
    {
        std::lock_guard<std::mutex> lk(job_mtx);
        for (size_t i = 0; i < job_q.size(); ++i) {
            if (job_q[i]->run_at <= now) { j = job_q[i]; job_q.erase(job_q.begin() + i); break; }
        }
    }
    if (!j) { usleep(12000); return; }
    std::string r = "{\"ok\":true}";
    try { r = j->fn(); }
    catch (std::exception &e) { r = std::string("{\"ok\":false,\"err\":\"") + e.what() + "\"}"; }
    catch (...) { r = "{\"ok\":false,\"err\":\"exception\"}"; }
    {
        std::lock_guard<std::mutex> lk(job_mtx);
        j->result = r;
        j->done = true;
        job_cv.notify_all();
    }
}

/* ------------------------------------------------------------------ main */
static std::atomic<bool> g_stop(false);
static void onSignal(int) { g_stop = true; }

int main(int argc, char **argv) {
    const char *h = getenv("SIP_HOME");
    if (h && *h) HOME_DIR = h;
    CONF_FILE = HOME_DIR + "/sipclient.conf";
    LOG_FILE  = HOME_DIR + "/daemon.log";
    SOCK_FILE = HOME_DIR + "/ctl.sock";
    MSG_FILE  = HOME_DIR + "/msgs.jsonl";

    mkdir(HOME_DIR.c_str(), 0755);
    if (!loadConfig(CONF_FILE)) {
        logf("config: %s missing, using defaults", CONF_FILE.c_str());
    }
    logf("=== sipclientd v3.1.1 start, user=%s server=%s:%d transport=%s video=%d",
         cfg.user.c_str(), cfg.server.c_str(), cfg.port, cfg.transport.c_str(), (int)cfg.video);

    if (!getenv("ALSA_CONFIG_PATH")) setenv("ALSA_CONFIG_PATH", "/usr/share/alsa/alsa.conf", 0);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, onSignal);
    signal(SIGINT, onSignal);

    app = new SipApp();
    try {
        app->start();
    } catch (Error &e) {
        logf("fatal: pjsip init failed: %s", e.info().c_str());
        fprintf(stderr, "pjsip init failed: %s\n", e.info().c_str());
        return 1;
    }

    std::thread(ctlServer).detach();
    std::thread(ticker).detach();

    while (!g_stop) pumpJobs();

    logf("=== shutdown");
    app->stop();
    return 0;
}