// ascii_player.cpp
// Plays a video in the terminal as ASCII art with synced audio.
// Build: g++ -O2 -std=c++17 ascii_player.cpp -o ascii_player -lSDL2 -lpthread

#include <SDL2/SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

// -- playback state --

static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_paused{false};
static std::atomic<bool> g_muted{false};
static std::atomic<double> g_volume{1.0};
static std::atomic<long> g_audioPosFrames{0};
static std::atomic<bool> g_seekRequested{false};
static std::atomic<double> g_seekDeltaAccum{0.0};

static std::vector<int16_t> g_pcm;
static double g_audioDurationSeconds = 0;

static struct termios g_origTermios;
static bool g_rawModeEnabled = false;
static SDL_AudioDeviceID g_audioDev = 0;
static bool g_audioAvailable = false;

static const char* SIMPLE_RAMP = " .:-=+*#%@";
// Paul Bourke's density ramp, reversed for a dark terminal background:
// sparse glyphs = dark pixels, dense glyphs = bright pixels.
static const char* DETAILED_RAMP =
    " .'`^\",:;Il!i><~+_-?][}{1)(|/tfjrxnuvczXYUJCLQ0OZmwqpdbkhao*#MW&8%B@$";
static const double CHAR_ASPECT = 0.5; // terminal glyphs are ~2x taller than wide

// -- child process helper --

struct ChildProcess {
    pid_t pid = -1;
    int readFd = -1;
    int exitStatus = -1;

    bool start(const std::vector<std::string>& args) {
        int pipefd[2];
        if (pipe(pipefd) != 0) return false;
        pid_t p = fork();
        if (p < 0) { close(pipefd[0]); close(pipefd[1]); return false; }
        if (p == 0) {
            dup2(pipefd[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) dup2(devnull, STDERR_FILENO);
            close(pipefd[0]);
            close(pipefd[1]);
            std::vector<char*> argv;
            for (auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        pid = p;
        close(pipefd[1]);
        readFd = pipefd[0];
        return true;
    }

    std::string readAll() {
        std::string result;
        char buf[65536];
        ssize_t n;
        while ((n = read(readFd, buf, sizeof(buf))) > 0) result.append(buf, n);
        close(readFd);
        readFd = -1;
        int status = 0;
        waitpid(pid, &status, 0);
        exitStatus = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        pid = -1;
        return result;
    }

    bool readFully(uint8_t* dst, size_t len) {
        size_t off = 0;
        while (off < len) {
            ssize_t n = read(readFd, dst + off, len - off);
            if (n <= 0) return false;
            off += (size_t) n;
        }
        return true;
    }

    void terminate() {
        if (pid > 0) {
            kill(pid, SIGKILL);
            int status;
            waitpid(pid, &status, 0);
            pid = -1;
        }
        if (readFd >= 0) { close(readFd); readFd = -1; }
    }
};

// -- audio --

// Runs on SDL's audio thread; pausing just stops SDL from calling this,
// so g_audioPosFrames only advances while actually playing.
static void audioCallback(void*, Uint8* stream, int len) {
    int16_t* out = reinterpret_cast<int16_t*>(stream);
    int samples = len / (int) sizeof(int16_t);
    long pos = g_audioPosFrames.load();
    double vol = g_muted.load() ? 0.0 : g_volume.load();
    long total = (long) g_pcm.size();

    for (int i = 0; i < samples; i++) {
        long idx = pos * 2 + i;
        if (idx < total) {
            double s = g_pcm[idx] * vol;
            s = std::max(-32768.0, std::min(32767.0, s));
            out[i] = (int16_t) s;
        } else {
            out[i] = 0;
        }
    }
    g_audioPosFrames.store(pos + samples / 2);
}

static void extractAudio(const std::string& videoPath) {
    ChildProcess p;
    p.start({"ffmpeg", "-hide_banner", "-loglevel", "error", "-i", videoPath,
             "-vn", "-ar", "44100", "-ac", "2", "-f", "s16le", "-"});
    std::string raw = p.readAll();
    g_pcm.resize(raw.size() / 2);
    if (!raw.empty()) memcpy(g_pcm.data(), raw.data(), g_pcm.size() * 2);
    g_audioDurationSeconds = g_pcm.size() / 2.0 / 44100.0;
}

static bool initAudio() {
    if (g_pcm.empty()) { g_audioAvailable = false; return false; }
    if (SDL_Init(SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "(audio init failed: %s)\n", SDL_GetError());
        return false;
    }
    SDL_AudioSpec want;
    SDL_zero(want);
    want.freq = 44100;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audioCallback;
    SDL_AudioSpec have;
    g_audioDev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audioDev == 0) {
        fprintf(stderr, "(no audio device: %s)\n", SDL_GetError());
        return false;
    }
    g_audioAvailable = true;
    SDL_PauseAudioDevice(g_audioDev, 0);
    return true;
}

// -- ffprobe / ffmpeg --

static void detectVideoInfo(const std::string& videoPath, double& w, double& h, double& fps) {
    w = 640; h = 360; fps = 24.0;
    ChildProcess p;
    p.start({"ffprobe", "-v", "error", "-select_streams", "v:0",
              "-show_entries", "stream=width,height,r_frame_rate",
              "-of", "csv=p=0", videoPath});
    std::string out = p.readAll();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    size_t c1 = out.find(',');
    size_t c2 = out.find(',', c1 == std::string::npos ? 0 : c1 + 1);
    if (c1 == std::string::npos || c2 == std::string::npos) return;
    try {
        w = std::stod(out.substr(0, c1));
        h = std::stod(out.substr(c1 + 1, c2 - c1 - 1));
        std::string rate = out.substr(c2 + 1);
        size_t slash = rate.find('/');
        if (slash != std::string::npos) {
            double num = std::stod(rate.substr(0, slash));
            double den = std::stod(rate.substr(slash + 1));
            if (den > 0) fps = num / den;
        } else {
            fps = std::stod(rate);
        }
    } catch (...) { /* keep defaults */ }
}

static double detectDuration(const std::string& videoPath) {
    ChildProcess p;
    p.start({"ffprobe", "-v", "error", "-show_entries", "format=duration",
              "-of", "csv=p=0", videoPath});
    std::string out = p.readAll();
    try { return std::stod(out); } catch (...) { return 0; }
}

static bool checkDependency(const std::string& exe) {
    ChildProcess p;
    if (!p.start({exe, "-version"})) return false;
    p.readAll();
    return p.exitStatus == 0;
}

static std::vector<std::string> buildFfmpegVideoCmd(const std::string& videoPath, int w, int h,
                                                     double fps, double startSeconds, bool colorMode) {
    std::vector<std::string> cmd = {"ffmpeg", "-hide_banner", "-loglevel", "error"};
    if (startSeconds > 0) {
        cmd.push_back("-ss");
        cmd.push_back(std::to_string(startSeconds));
    }
    cmd.push_back("-i");
    cmd.push_back(videoPath);
    cmd.push_back("-vf");
    cmd.push_back("scale=" + std::to_string(w) + ":" + std::to_string(h) + ":flags=lanczos");
    cmd.push_back("-r");
    cmd.push_back(std::to_string(fps));
    cmd.push_back("-pix_fmt");
    cmd.push_back(colorMode ? "rgb24" : "gray");
    cmd.push_back("-f");
    cmd.push_back("rawvideo");
    cmd.push_back("-");
    return cmd;
}

// -- rendering --

static void renderFrameMono(const std::vector<uint8_t>& gray, int w, int h, const std::string& ramp, std::string& out) {
    out.clear();
    int rampLen = (int) ramp.size();
    for (int y = 0; y < h; y++) {
        int rowOff = y * w;
        for (int x = 0; x < w; x++) {
            int lum = gray[rowOff + x];
            out += ramp[(lum * (rampLen - 1)) / 255];
        }
        out += '\n';
    }
}

static void renderFrameColor(const std::vector<uint8_t>& rgb, int w, int h, const std::string& ramp, std::string& out) {
    out.clear();
    int rampLen = (int) ramp.size();
    for (int y = 0; y < h; y++) {
        int rowOff = y * w * 3;
        int lastR = -1, lastG = -1, lastB = -1;
        for (int x = 0; x < w; x++) {
            int i = rowOff + x * 3;
            int r = rgb[i], g = rgb[i + 1], b = rgb[i + 2];
            int lum = (int) (0.299 * r + 0.587 * g + 0.114 * b);
            if (r != lastR || g != lastG || b != lastB) {
                out += "\033[38;2;" + std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b) + "m";
                lastR = r; lastG = g; lastB = b;
            }
            out += ramp[(lum * (rampLen - 1)) / 255];
        }
        out += "\033[0m\n";
    }
}

static std::string fmtTime(double seconds) {
    if (seconds < 0) seconds = 0;
    int s = (int) seconds;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", s / 60, s % 60);
    return buf;
}

static std::string fmtFps(double fps) {
    char buf[16];
    if (fps == std::floor(fps)) snprintf(buf, sizeof(buf), "%d", (int) fps);
    else snprintf(buf, sizeof(buf), "%.2f", fps);
    return buf;
}

static void appendStatusLine(std::string& out, double elapsed, double total) {
    int volPct = (int) std::round(g_volume.load() * 100);
    out += "\033[2K";
    out += g_paused.load() ? "PAUSED" : "PLAYING";
    out += " | ";
    out += g_muted.load() ? "MUTED" : ("vol " + std::to_string(volPct) + "%");
    out += " | " + fmtTime(elapsed) + " / " + fmtTime(total);
    out += " | [space]pause [q]quit [m]mute [up/down]vol [left/right]seek";
}

// -- terminal / keyboard --

static std::pair<int, int> detectTerminalSize() {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        return {ws.ws_col, ws.ws_row};
    }
    return {80, 24};
}

static void enableRawMode() {
    if (tcgetattr(STDIN_FILENO, &g_origTermios) != 0) {
        fprintf(stderr, "(interactive keyboard controls unavailable: not a tty)\n");
        return;
    }
    struct termios raw = g_origTermios;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) g_rawModeEnabled = true;
}

static void restoreTerminalMode() {
    if (g_rawModeEnabled) tcsetattr(STDIN_FILENO, TCSANOW, &g_origTermios);
}

static bool byteAvailable() {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(STDIN_FILENO, &set);
    struct timeval tv{0, 0};
    return select(STDIN_FILENO + 1, &set, nullptr, nullptr, &tv) > 0;
}

static void changeVolume(double delta) {
    double v = g_volume.load() + delta;
    v = std::max(0.0, std::min(2.0, v));
    g_volume.store(v);
    g_muted.store(false);
}

static void requestSeek(double deltaSeconds) {
    g_seekDeltaAccum.store(g_seekDeltaAccum.load() + deltaSeconds);
    g_seekRequested.store(true);
}

static void keyListenerLoop() {
    char c;
    while (!g_quit.load()) {
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n == 0) break;
        if (n < 0) continue;
        switch (c) {
            case 'q': case 'Q': g_quit.store(true); break;
            case ' ': case 'p': case 'P': g_paused.store(!g_paused.load()); break;
            case 'm': case 'M': g_muted.store(!g_muted.load()); break;
            case '+': case '=': changeVolume(0.1); break;
            case '-': case '_': changeVolume(-0.1); break;
            case 27: // ESC - maybe an arrow-key sequence
                if (byteAvailable()) {
                    char c2;
                    if (read(STDIN_FILENO, &c2, 1) <= 0) break;
                    if (c2 == '[' && byteAvailable()) {
                        char c3;
                        if (read(STDIN_FILENO, &c3, 1) <= 0) break;
                        switch (c3) {
                            case 'A': changeVolume(0.1); break;   // Up
                            case 'B': changeVolume(-0.1); break;  // Down
                            case 'C': requestSeek(5); break;      // Right
                            case 'D': requestSeek(-5); break;     // Left
                            default: break;
                        }
                    }
                }
                break;
            default: break;
        }
    }
}

// -- misc --

static std::string toLower(std::string s) {
    for (auto& c : s) c = (char) tolower((unsigned char) c);
    return s;
}

static void printUsage() {
    fprintf(stderr, "Usage:\n");
    fprintf(stderr, "  ascii_player <video-file>                 auto-fit terminal\n");
    fprintf(stderr, "  ascii_player <video-file> native           exact source resolution\n");
    fprintf(stderr, "  ascii_player <video-file> <cols> <rows>    fit within this box\n");
    fprintf(stderr, "  add --color anywhere for colored ASCII\n");
    fprintf(stderr, "  add --detailed to force the 69-char fine ramp, --simple to force the 10-char ramp\n");
    fprintf(stderr, "  (default: chosen automatically based on rendered width)\n");
}

static void cleanup() {
    restoreTerminalMode();
    printf("\033[0m\033[?25h\n");
    fflush(stdout);
    if (g_audioDev) SDL_CloseAudioDevice(g_audioDev);
    if (g_audioAvailable) SDL_Quit();
}

static void handleSigint(int) { g_quit.store(true); }

// -- main --

int main(int argc, char** argv) {
    std::vector<std::string> rawArgs(argv + 1, argv + argc);
    bool colorMode = false;
    bool forceSimple = false, forceDetailed = false;
    std::vector<std::string> positional;
    for (auto& a : rawArgs) {
        if (a == "--color") colorMode = true;
        else if (a == "--simple") forceSimple = true;
        else if (a == "--detailed") forceDetailed = true;
        else positional.push_back(a);
    }
    if (positional.empty()) { printUsage(); return 1; }

    std::string videoPath = positional[0];
    if (access(videoPath.c_str(), F_OK) != 0) {
        fprintf(stderr, "File not found: %s\n", videoPath.c_str());
        return 1;
    }

    if (!checkDependency("ffmpeg") || !checkDependency("ffprobe")) {
        fprintf(stderr, "Error: ffmpeg/ffprobe not found on PATH. Please install ffmpeg.\n");
        return 1;
    }

    signal(SIGINT, handleSigint);

    double videoW, videoH, fps;
    detectVideoInfo(videoPath, videoW, videoH, fps);
    double totalDuration = detectDuration(videoPath);

    bool nativeMode = positional.size() >= 2 && toLower(positional[1]) == "native";
    int outW, outH;

    if (nativeMode) {
        outW = std::max(1, (int) videoW);
        outH = std::max(1, (int) std::round(videoH * CHAR_ASPECT));
        auto term = detectTerminalSize();
        if (outW > term.first || outH > term.second) {
            printf("Warning: native size is %d cols x %d rows, larger than your %d x %d terminal.\n"
                   "It will wrap/scroll unless you enlarge the window or shrink the font.\n"
                   "Continuing in 3s (Ctrl+C to abort)...\n", outW, outH, term.first, term.second);
            fflush(stdout);
            sleep(3);
        }
    } else {
        int maxCols, maxRows;
        if (positional.size() >= 3) {
            maxCols = std::stoi(positional[1]);
            maxRows = std::stoi(positional[2]);
        } else {
            auto term = detectTerminalSize();
            maxCols = term.first;
            maxRows = std::max(term.second - 2, 4); // leave room for the status line
        }
        double scaleW = maxCols / videoW;
        double scaleH = maxRows / (videoH * CHAR_ASPECT);
        double scale = std::min(scaleW, scaleH);
        outW = std::max(1, (int) std::round(videoW * scale));
        outH = std::max(1, (int) std::round(videoH * scale * CHAR_ASPECT));
    }

    // Below ~100 columns the detailed ramp looks noisier, not smoother.
    bool useDetailed = forceDetailed || (!forceSimple && outW >= 100);
    const std::string activeRamp = useDetailed ? DETAILED_RAMP : SIMPLE_RAMP;

    printf("Source: %dx%d @ %s fps   Rendering: %d cols x %d rows (%s, %s ramp, %d levels)\n",
           (int) videoW, (int) videoH, fmtFps(fps).c_str(), outW, outH,
           colorMode ? "color ASCII" : "ASCII",
           useDetailed ? "detailed" : "simple",
           (int) activeRamp.size());
    printf("Controls: [space/p] pause  [q] quit  [m] mute  [up/down] volume  [left/right] seek 5s\n");
    fflush(stdout);

    extractAudio(videoPath);
    initAudio();

    enableRawMode();
    std::thread keyThread(keyListenerLoop);
    keyThread.detach();

    size_t frameBytes = colorMode ? (size_t) outW * outH * 3 : (size_t) outW * outH;
    std::vector<uint8_t> frameBuf(frameBytes);
    long frameIntervalNanos = (long) (1e9 / fps);
    std::string outStr;
    outStr.reserve((size_t) outW * outH * (colorMode ? 24 : 2));

    printf("\033[?25l\033[2J\033[H");
    fflush(stdout);

    double basePosition = 0;

    while (!g_quit.load()) {
        ChildProcess videoProc;
        videoProc.start(buildFfmpegVideoCmd(videoPath, outW, outH, fps, basePosition, colorMode));

        g_audioPosFrames.store((long) (basePosition * 44100));
        if (g_audioAvailable && !g_paused.load()) SDL_PauseAudioDevice(g_audioDev, 0);

        auto segmentStart = std::chrono::steady_clock::now();
        long frameNum = 0;
        bool audioPausedForThis = false;
        std::chrono::steady_clock::time_point pauseStart{};

        while (!g_quit.load() && !g_seekRequested.load()) {
            if (g_paused.load()) {
                if (!audioPausedForThis) {
                    if (g_audioAvailable) SDL_PauseAudioDevice(g_audioDev, 1);
                    audioPausedForThis = true;
                    pauseStart = std::chrono::steady_clock::now();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                continue;
            } else if (audioPausedForThis) {
                segmentStart += (std::chrono::steady_clock::now() - pauseStart);
                if (g_audioAvailable) SDL_PauseAudioDevice(g_audioDev, 0);
                audioPausedForThis = false;
            }

            if (!videoProc.readFully(frameBuf.data(), frameBuf.size())) {
                g_quit.store(true);
                break;
            }

            auto targetTime = segmentStart + std::chrono::nanoseconds(frameNum * frameIntervalNanos);
            auto now = std::chrono::steady_clock::now();
            if (now < targetTime) {
                std::this_thread::sleep_until(targetTime);
            } else if (now - targetTime > std::chrono::nanoseconds(frameIntervalNanos * 3)) {
                frameNum++;
                continue; // fell behind; skip drawing to keep audio/video in sync
            }

            double elapsed = basePosition + frameNum / fps;
            if (colorMode) renderFrameColor(frameBuf, outW, outH, activeRamp, outStr);
            else renderFrameMono(frameBuf, outW, outH, activeRamp, outStr);
            appendStatusLine(outStr, elapsed, totalDuration);

            fputs("\033[H", stdout);
            fwrite(outStr.data(), 1, outStr.size(), stdout);
            fflush(stdout);

            frameNum++;
        }

        videoProc.terminate();

        if (g_seekRequested.load()) {
            double played = frameNum / fps;
            double newPos = basePosition + played + g_seekDeltaAccum.load();
            newPos = std::max(0.0, std::min(newPos, std::max(0.0, totalDuration - 0.2)));
            basePosition = newPos;
            g_seekDeltaAccum.store(0);
            g_seekRequested.store(false);
        }
    }

    cleanup();
    return 0;
}
