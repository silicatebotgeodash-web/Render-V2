#include <Geode/Geode.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/modify/CCDirector.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include <filesystem>
#include <chrono>
#include "audio.hpp"

using namespace geode::prelude;
namespace fs = std::filesystem;

static int get(char const* k, int def) { return Mod::get()->getSavedValue<int>(k, def); }
static void put(char const* k, int v) { Mod::get()->setSavedValue<int>(k, v); }
static fs::path outDir() { return Mod::get()->getSaveDir() / "renders"; }
static void say(std::string const& s) { FLAlertLayer::create("Render Studio", s, "OK")->show(); }

struct Recorder {
    AMediaCodec* codec = nullptr;
    AMediaMuxer* muxer = nullptr;
    ANativeWindow* window = nullptr;
    EGLSurface surface = EGL_NO_SURFACE;
    int fd = -1, track = -1, w = 0, h = 0, fps = 60;
    int64_t frames = 0;
    bool active = false, held = false, failed = false, muxing = false;
    fs::path file;
    Cuts cuts;
    std::string song;
    std::chrono::steady_clock::time_point began;

    void release() {
        if (surface != EGL_NO_SURFACE) eglDestroySurface(eglGetCurrentDisplay(), surface);
        if (window) ANativeWindow_release(window);
        if (codec) { AMediaCodec_stop(codec); AMediaCodec_delete(codec); }
        if (muxer) { if (muxing && AMediaMuxer_stop(muxer) != AMEDIA_OK) failed = true; AMediaMuxer_delete(muxer); }
        if (fd >= 0) close(fd);
        surface = EGL_NO_SURFACE; window = nullptr; codec = nullptr; muxer = nullptr;
        fd = track = -1; active = muxing = false;
    }

    std::string open() {
        w = get("w", 1920); h = get("h", 1080); fps = get("fps", 60);
        int mbps = get("mbps", 20);
        if (w < 320 || h < 240 || w > 7680 || h > 4320 || w % 2 || h % 2) return "Resolusi harus genap, 320x240 sampai 7680x4320.";
        if (fps < 1 || fps > 240 || mbps < 1 || mbps > 400) return "FPS 1-240, bitrate 1-400 Mbps.";
        auto makeSurface = reinterpret_cast<media_status_t(*)(AMediaCodec*, ANativeWindow**)>(dlsym(RTLD_DEFAULT, "AMediaCodec_createInputSurface"));
        if (!makeSurface) return "Butuh Android 8 atau lebih baru.";

        std::error_code ec;
        fs::create_directories(outDir(), ec);
        auto space = fs::space(outDir(), ec);
        if (!ec && space.available < 500ull * 1024 * 1024) return "Sisa penyimpanan kurang dari 500 MB.";

        char const* mime = get("hevc", 0) ? "video/hevc" : "video/avc";
        codec = AMediaCodec_createEncoderByType(mime);
        if (!codec) return "Codec ini tidak ada di HP kamu.";
        auto f = AMediaFormat_new();
        AMediaFormat_setString(f, "mime", mime);
        AMediaFormat_setInt32(f, "width", w);
        AMediaFormat_setInt32(f, "height", h);
        AMediaFormat_setInt32(f, "bitrate", mbps * 1000000);
        AMediaFormat_setInt32(f, "frame-rate", fps);
        AMediaFormat_setInt32(f, "i-frame-interval", 1);
        AMediaFormat_setInt32(f, "color-format", 0x7F000789); // input Surface
        auto st = AMediaCodec_configure(codec, f, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
        AMediaFormat_delete(f);
        if (st != AMEDIA_OK) return fmt::format("Encoder HP menolak {}x{} {}fps {} (kode {}). Coba 3840x2160 atau 1920x1080, turunkan FPS, atau ganti codec.", w, h, fps, mime, (int)st);
        if (makeSurface(codec, &window) != AMEDIA_OK) return "Gagal membuat input surface.";

        auto dpy = eglGetCurrentDisplay();
        EGLint id = 0, n = 0;
        eglQueryContext(dpy, eglGetCurrentContext(), EGL_CONFIG_ID, &id);
        EGLint attr[] = { EGL_CONFIG_ID, id, EGL_NONE };
        EGLConfig cfg;
        if (!eglChooseConfig(dpy, attr, &cfg, 1, &n) || n != 1) return "Konfigurasi EGL tidak ditemukan.";
        surface = eglCreateWindowSurface(dpy, cfg, window, nullptr);
        if (surface == EGL_NO_SURFACE) return "GPU HP ini tidak cocok dengan surface encoder.";
        if (AMediaCodec_start(codec) != AMEDIA_OK) return "Encoder gagal dimulai.";

        file = outDir() / fmt::format("render_{}x{}_{}fps_{}.mp4", w, h, fps, std::time(nullptr));
        fd = ::open(file.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0) return "File tidak bisa dibuat.";
        muxer = AMediaMuxer_new(fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
        return muxer ? "" : "Muxer gagal dibuat.";
    }

    void start() {
        if (active) return;
        auto err = open();
        if (!err.empty()) { release(); say(err); return; }
        auto level = PlayLayer::get()->m_level;
        std::string path = level->m_songID > 0
            ? std::string(MusicDownloadManager::sharedState()->pathForSong(level->m_songID))
            : std::string(CCFileUtils::get()->fullPathForFilename(
                  LevelTools::getAudioFileName(level->m_audioTrack).c_str(), false));
        if (path.starts_with("assets/")) path.erase(0, 7);
        song = path.starts_with("/") ? path : "file:///android_asset/" + path;
        cuts.clear();
        frames = 0; held = failed = false; active = true;
        began = std::chrono::steady_clock::now();
    }

    void drain(bool end) {
        AMediaCodecBufferInfo info;
        int waits = 0;
        while (true) {
            auto i = AMediaCodec_dequeueOutputBuffer(codec, &info, end ? 10000 : 0);
            if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
                if (!end) return;
                if (++waits > 500) { failed = true; return; }
            } else if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                auto f = AMediaCodec_getOutputFormat(codec);
                track = AMediaMuxer_addTrack(muxer, f);
                AMediaFormat_delete(f);
                muxing = track >= 0 && AMediaMuxer_start(muxer) == AMEDIA_OK;
                if (!muxing) failed = true;
            } else if (i >= 0) {
                size_t size = 0;
                auto data = AMediaCodec_getOutputBuffer(codec, i, &size);
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) info.size = 0;
                if (data && info.size > 0 && muxing && AMediaMuxer_writeSampleData(muxer, track, data, &info) != AMEDIA_OK) failed = true;
                bool eos = info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
                AMediaCodec_releaseOutputBuffer(codec, i, false);
                if (eos || failed) return;
            }
        }
    }

    void frame(PlayLayer* layer) {
        drain(false);
        if (cuts.empty()) cuts.push_back({0, layer->m_levelSettings->m_songOffset + layer->m_gameState.m_levelTime});
        auto dpy = eglGetCurrentDisplay();
        auto ctx = eglGetCurrentContext();
        auto draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
        GLint vp[4];
        glGetIntegerv(GL_VIEWPORT, vp);
        if (!eglMakeCurrent(dpy, surface, surface, ctx)) { failed = true; return; }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        // native: digambar ulang pada piksel target, rasio dijaga (letterbox)
        auto win = CCDirector::get()->getWinSize();
        float s = std::min(w / win.width, h / win.height);
        int vw = win.width * s, vh = win.height * s;
        glViewport((w - vw) / 2, (h - vh) / 2, vw, vh);
        layer->visit();
        auto stamp = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(eglGetProcAddress("eglPresentationTimeANDROID"));
        if (stamp) stamp(dpy, surface, frames * 1000000000LL / fps);
        if (!eglSwapBuffers(dpy, surface)) failed = true; // blok bila antrean encoder penuh
        eglMakeCurrent(dpy, draw, read, ctx);
        glViewport(vp[0], vp[1], vp[2], vp[3]);
        ++frames;
    }

    void stop() {
        if (!active) return;
        auto eos = reinterpret_cast<media_status_t(*)(AMediaCodec*)>(dlsym(RTLD_DEFAULT, "AMediaCodec_signalEndOfInputStream"));
        if (eos && eos(codec) == AMEDIA_OK) drain(true); else failed = true;
        release();
        std::error_code ec;
        if (failed || !frames) {
            fs::remove(file, ec);
            say("Render gagal. Periksa penyimpanan, atau turunkan resolusi/FPS.");
        } else {
            auto out = file;
            out.replace_filename(file.stem().string() + "_audio.mp4");
            auto err = mixSong(file.string(), out.string(), song, cuts, frames, fps, get("akbps", 256));
            if (err.empty()) fs::remove(file, ec);
            else fs::remove(out, ec);
            say(fmt::format("Selesai: {:.1f} detik.\n{}\n{}", (double)frames / fps,
                err.empty() ? "Dengan musik." : "Video bisu disimpan. " + err,
                (err.empty() ? out : file).string()));
        }
    }

    std::string status() {
        if (!active) return "Siap";
        double real = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        double video = (double)frames / fps;
        auto pl = PlayLayer::get();
        float pct = pl ? pl->getCurrentPercent() : 0;
        double eta = pct > 1 ? real * (100 - pct) / pct : -1;
        return fmt::format("{} | {:.1f}s video | {:.2f}x | {:.0f}% | sisa {}", held ? "Jeda" : "Encoding",
            video, real > 0 ? video / real : 0, pct, eta < 0 ? std::string("-") : fmt::format("{:.0f}s", eta));
    }
} rec;

class Studio : public geode::Popup {
    CCNode* page = nullptr;
    int tab = 0;

    void button(std::string const& text, float x, float y, ccColor3B color, geode::Function<void()> fn) {
        auto spr = ButtonSprite::create(text.c_str(), "bigFont.fnt", "square02_small.png", .7f);
        spr->setColor(color);
        spr->setScale(.7f);
        auto b = CCMenuItemExt::createSpriteExtra(spr, [fn = std::move(fn)](auto*) mutable { fn(); });
        b->setPosition({x, y});
        auto menu = CCMenu::create();
        menu->setPosition({0, 0});
        menu->addChild(b);
        page->addChild(menu);
    }
    void label(std::string const& text, float x, float y, float scale = .4f) {
        auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        l->setPosition({x, y});
        l->limitLabelWidth(340, scale, .1f);
        page->addChild(l);
    }
    void number(char const* key, char const* name, int def, float x, float y) {
        label(name, x, y + 22, .35f);
        auto in = TextInput::create(90, name);
        in->setCommonFilter(CommonFilter::Uint);
        in->setString(std::to_string(get(key, def)));
        in->setCallback([key](std::string const& s) { put(key, numFromString<int>(s).unwrapOr(0)); });
        in->setPosition({x, y});
        page->addChild(in);
    }
    void preset(int w, int h, int fps, int mbps) {
        put("w", w); put("h", h); put("fps", fps); put("mbps", mbps);
        render(1);
    }
    void render(int t) {
        tab = t;
        if (page) page->removeFromParent();
        page = CCNode::create();
        m_mainLayer->addChild(page);
        ccColor3B cyan{0, 210, 230}, violet{145, 90, 255};
        char const* names[] = {"Recorder", "Render", "Presets", "Exports"};
        for (int i = 0; i < 4; ++i)
            button(names[i], 60 + i * 100, 205, i == tab ? cyan : violet, [this, i] { render(i); });

        if (tab == 0) {
            label(rec.status(), 210, 150);
            if (!rec.active) button("Record", 210, 90, cyan, [this] { rec.start(); if (rec.active) onClose(nullptr); });
            else {
                button(rec.held ? "Lanjut" : "Pause", 150, 90, violet, [this] { rec.held = !rec.held; render(0); });
                button("Stop", 270, 90, cyan, [this] { rec.stop(); render(0); });
            }
            label("Audio: musik level (tanpa SFX)", 210, 40, .3f);
        } else if (tab == 1) {
            if (rec.active) return label("Stop render dulu", 210, 110);
            number("w", "Lebar", 1920, 75, 140);
            number("h", "Tinggi", 1080, 185, 140);
            number("fps", "FPS", 60, 290, 140);
            number("mbps", "Mbps", 20, 370, 140);
            button(get("hevc", 0) ? "Codec: HEVC" : "Codec: AVC", 210, 80, violet, [this] { put("hevc", !get("hevc", 0)); render(1); });
            number("akbps", "Audio kbps", 256, 370, 80);
            label("4K ke atas berat: HP bisa panas atau menolak", 210, 35, .3f);
        } else if (tab == 2) {
            if (rec.active) return label("Stop render dulu", 210, 110);
            button("1080p60", 110, 145, cyan, [this] { preset(1920, 1080, 60, 20); });
            button("1440p60", 210, 145, cyan, [this] { preset(2560, 1440, 60, 35); });
            button("Showcase 4K60", 320, 145, cyan, [this] { preset(3840, 2160, 60, 60); });
            button("Ultra 8K30", 150, 85, violet, [this] { preset(7680, 4320, 30, 120); });
            button("Custom", 270, 85, violet, [this] { render(1); });
        } else {
            std::error_code ec;
            float y = 165;
            for (auto const& e : fs::directory_iterator(outDir(), ec)) {
                if (y < 60) break;
                label(fmt::format("{} ({:.1f} MB)", e.path().filename().string(), e.file_size(ec) / 1048576.0), 210, y, .3f);
                y -= 20;
            }
            button("Lokasi folder", 210, 30, violet, [] { say(outDir().string()); });
        }
    }
    bool init() {
        if (!Popup::init(420.f, 250.f, "square02b_001.png")) return false;
        m_bgSprite->setColor({14, 14, 24});
        setTitle("Render Studio");
        render(0);
        return true;
    }
public:
    static Studio* create() {
        auto p = new Studio;
        if (p->init()) { p->autorelease(); return p; }
        delete p;
        return nullptr;
    }
};

class $modify(CCScheduler) {
    void update(float dt) {
        auto pl = PlayLayer::get();
        // offline: satu frame = 1/fps waktu game
        if (rec.active && !rec.held && pl && !pl->m_isPaused) dt = 1.f / rec.fps;
        CCScheduler::update(dt);
    }
};
class $modify(CCDirector) {
    void drawScene() {
        CCDirector::drawScene();
        auto pl = PlayLayer::get();
        if (rec.active && !rec.held && pl && !pl->m_isPaused) {
            rec.frame(pl);
            if (rec.failed) rec.stop();
        }
    }
};
class $modify(PlayLayer) {
    void resetLevel() {
        PlayLayer::resetLevel();
        // ulang dari awal: lagu di video juga ikut diulang
        if (rec.active && rec.frames) rec.cuts.push_back({rec.frames, m_levelSettings->m_songOffset + m_gameState.m_levelTime});
    }
    void onQuit() {
        rec.stop();
        PlayLayer::onQuit();
    }
};
class $modify(RSPause, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto menu = this->getChildByID("right-button-menu");
        if (!menu) return;
        auto b = CCMenuItemExt::createSpriteExtra(ButtonSprite::create("RS"), [](auto*) { Studio::create()->show(); });
        menu->addChild(b);
        menu->updateLayout();
    }
};
