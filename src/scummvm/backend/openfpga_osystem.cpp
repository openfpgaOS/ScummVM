/*
 * openfpga_osystem.cpp -- ScummVM OSystem backend for openfpgaOS
 */

#define FORBIDDEN_SYMBOL_ALLOW_ALL
#include "openfpga_osystem.h"

#include "backends/mutex/null/null-mutex.h"
#include "backends/timer/default/default-timer.h"
#include "backends/events/default/default-events.h"
#include "common/config-manager.h"
#include "common/memstream.h"
#include "common/stream.h"
#include "openfpga_audiocd.h"
#include "openfpga_fs.h"
#include "openfpga_midi.h"
#include "openfpga_mixer.h"
#include "openfpga_save.h"
#include "splash_logo.h"
#include "audio/mixer.h"
#include "graphics/font.h"
#include "graphics/fontman.h"
#include "graphics/surface.h"

extern "C" {
#include <of_cache.h>
#include <of_caps.h>
#include <of_file.h>
#include <of_gpu.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
}

/* ═══════════════════════════════════════════════════════════════════
 * OpenFPGAGraphicsManager
 * ═══════════════════════════════════════════════════════════════════ */

/* Self-pointer so the free function openfpga_show_splash() can reach the
 * graphics manager without a cross-cast through the virtual BaseBackend. */
static OpenFPGAGraphicsManager *g_splashGfx = nullptr;

/* Audio-pump re-entrancy flag.  Set while ANY audio pump runs so a nested FS
 * read pulled by the mixer/CDDA -- which funnels through openfpga_pump_during_
 * load() -> openfpga_drive_audio_and_timers() on the FS read path -- no-ops
 * instead of re-entering the pump mid-mix.  CRITICAL: delayMillis()'s per-ms
 * pumps must set it too (via pumpAudioTick).  They used NOT to (they called
 * openfpga_audiocd_pump() / mgr->update() directly), so a CDDA/speech ISO read
 * re-entered the mixer mid-block and corrupted the output -- the LucasArts
 * CD-audio dropout and talkie-speech stutter.  SCI music is MIDI (no FS read
 * while playing), so it was spared, which made it look SCUMM-specific.  Declared
 * here (not just before delayMillis) so serviceCursorFromWork() can also bail
 * when a pump is in flight -- no cursor GPU flip mid audio-mix. */
static bool g_pumpBusy = false;

OpenFPGAGraphicsManager::OpenFPGAGraphicsManager()
    : _screenW(320), _screenH(200), _screenChangeID(0),
      _overlayVisible(false), _paletteDirty(false), _screenDirty(false),
      _cursorX(160), _cursorY(100), _cursorHotX(0), _cursorHotY(0),
      _cursorW(0), _cursorH(0), _cursorKeycolor(0), _cursorVisible(false),
      _gpuReady(false), _videoBufIdx(-1), _videoFence(0), _gpuCleanMask(0),
      _gpuStalled(false), _gpuStallToken(0), _gpuStallHold(0),
      _flipStallFrames(0),
      _splashActive(false), _keypadMode(false),
      _vkbdDimDirty(true), _vkbdDimBuiltMs(0),
      _lastEnginePresentMs(0) {
    memset(_screenBuf, 0, sizeof(_screenBuf));
    memset(_palette, 0, sizeof(_palette));
    memset(_cursorData, 0, sizeof(_cursorData));
    memset(&_vkbd, 0, sizeof(_vkbd));
    memset(_vkbdDim, 254, sizeof(_vkbdDim));   /* unbuilt table = solid black panel */
    g_splashGfx = this;
}

OpenFPGAGraphicsManager::~OpenFPGAGraphicsManager() {
}

static void getFramebufferMode(uint &fbW, uint &fbH, uint &fbStride) {
    of_video_mode_t mode;
    of_video_get_mode(&mode);

    if (mode.width == 0 || mode.height == 0 ||
        mode.color_mode != OF_VIDEO_MODE_8BIT) {
        /* Fall back to the physical 320x240 panel default, NOT the
         * OPENFPGA_SCREEN_W/H max (now 640x480): if this branch is ever hit
         * while a small game is live, a 640x480 guess would mis-size the blit. */
        fbW = 320;
        fbH = 240;
        fbStride = 320;
        return;
    }

    fbW = mode.width;
    fbH = mode.height;
    fbStride = mode.stride ? mode.stride : mode.width;
}

static uint32_t getFramebufferBytes() {
    uint fbW, fbH, fbStride;
    getFramebufferMode(fbW, fbH, fbStride);
    return fbStride * fbH;
}

/* Program the source framebuffer to the smallest hardware preset that fits the
 * game's surface.  This MUST be size-driven, not fixed to OPENFPGA_SCREEN_W/H:
 * the macros are now a 640x480 MAX, but programming 640x480 for EVERY game would
 * downscale the <=320x240 titles (SCUMM/AGI/SCI0-1.1) to a quarter of the panel.
 * Small games stay on the 320x240 full-screen scaler slot; only the larger
 * SCI32 surfaces switch to 640x480 (scaler slot 7).  Always 8-bit CLUT8. */
static void configureFramebufferMode(uint gameW, uint gameH) {
    const uint wantW = (gameW > 320 || gameH > 240) ? 640 : 320;
    const uint wantH = (gameW > 320 || gameH > 240) ? 480 : 240;

    /* Idempotent: skip the set_mode if the framebuffer is already in the target
     * mode.  This runs on every game's first frame (the splash->game handoff in
     * updateScreen), and re-latching the SAME mode would add a needless flash to
     * the existing <=320x240 8-bit games, which never had one before. */
    of_video_mode_t cur;
    of_video_get_mode(&cur);
    if (cur.width == wantW && cur.height == wantH &&
        cur.color_mode == OF_VIDEO_MODE_8BIT)
        return;

    of_video_mode_t mode;
    memset(&mode, 0, sizeof(mode));
    mode.width = wantW;
    mode.height = wantH;
    mode.color_mode = OF_VIDEO_MODE_8BIT;

    if (of_video_set_mode(&mode) != 0) {
        /* No 640x480 support on this firmware: the FB stays at its prior size
         * and a larger surface gets cropped to the top-left.  Log it so a
         * cropped SCI32 game is diagnosable over UART, not a silent mystery. */
        warning("[gfx] of_video_set_mode(%ux%u 8bit) failed; framebuffer stays "
                "at prior size, a larger surface will be cropped", wantW, wantH);
        of_video_set_color_mode(OF_VIDEO_MODE_8BIT);
    }
}

static void fbReset();   /* dirty-rect present state; defined below near copyRectToScreen */

void OpenFPGAGraphicsManager::initSize(uint width, uint height, const Graphics::PixelFormat *format) {
    if (width > OPENFPGA_SCREEN_W)
        width = OPENFPGA_SCREEN_W;
    if (height > OPENFPGA_SCREEN_H)
        height = OPENFPGA_SCREEN_H;
    _screenW = width;
    _screenH = height;
    memset(_screenBuf, 0, sizeof(_screenBuf));
    fbReset();   /* surface size changed: every video buffer is now stale */
    _screenChangeID++;
    _screenDirty = true;

    /* Size the mixer's base PCM cushion to the mode: hi-res games (SCI32
     * 640x480 -- LSL7) push 4.8x the pixels per frame, so a single heavy
     * compose+present stretch can outlast the 120 ms cushion the 320-wide
     * games were tuned for.  Only hi-res pays the extra latency; 320-wide
     * games keep the original 120 ms exactly. */
    extern void openfpga_mixer_set_base_cushion_ms(uint32 ms);
    openfpga_mixer_set_base_cushion_ms(width >= 512 ? 250 : 120);

    /* Game graphics only -- main() will flip to FRAMEBUFFER right
     * before engine->run().  Configure the color mode and clear here.
     *
     * EXCEPT while the boot splash is up: the engine calls initSize() during
     * init -- long before it has a real frame -- and an unconditional
     * clear+flip blanked the logo to black for the whole (slow) data load.
     * The mode is already configured for the splash (same fixed 8-bit FB), so
     * skip the blank entirely; the first real updateScreen() replaces the
     * logo with game content (and clears _splashActive). */
    if (!_splashActive) {
        configureFramebufferMode(_screenW, _screenH);
        of_video_clear(0);
        of_video_flip();
    }
}

void OpenFPGAGraphicsManager::setPalette(const byte *colors, uint start, uint num) {
    if (start >= 256)
        return;
    if (start + num > 256)
        num = 256 - start;
    memcpy(_palette + start * 3, colors, num * 3);
    _paletteDirty = true;
    _vkbdDimDirty = true;
}

void OpenFPGAGraphicsManager::grabPalette(byte *colors, uint start, uint num) const {
    if (start >= 256)
        return;
    if (start + num > 256)
        num = 256 - start;
    memcpy(colors, _palette + start * 3, num * 3);
}

/* ===== dirty-rect (bounding-box) present optimization ======================
 * SCI/engines redraw only what changed and hand us exact rects via
 * copyRectToScreen(), but updateScreen() used to blit AND cache-flush the full
 * 640x480 every frame.  In a point-and-click like LSL7 a typical frame changes
 * only a talking head / walking actor, so copying+flushing the union bounding
 * box of recent changes instead of the whole surface cuts the per-frame work
 * ~5-10x.  Video is triple-buffered (indices 0..2, strict round-robin), so a
 * buffer is reused every 3rd frame and must receive every change since IT was
 * last drawn -- we union the per-frame dirty boxes back to that buffer's last
 * render (tracked per index) and fall back to a full blit whenever the gap
 * exceeds our short history, a frame dirtied the whole surface, the keypad
 * overlay is up, or the surface was reconfigured.  Over-blitting is always
 * correct; only UNDER-blitting corrupts, so every _screenBuf writer marks dirty
 * and any uncertainty forces a full blit. */
static const int kFbHist  = 6;   /* dirty-box ring depth (>= the 3 video buffers) */
static const int kFbSlots = 4;   /* video buffer indices are 0..2 */
static Common::Rect s_fbBox[kFbHist];     /* union dirty box for each recent frame */
static bool         s_fbFull[kFbHist];    /* that frame dirtied the whole surface */
static uint32       s_fbFrame = 0;        /* monotonic frame counter */
static int32        s_fbDrawn[kFbSlots];  /* frame# each video buffer last received (-1 = stale) */
static Common::Rect s_fbCursor[kFbSlots]; /* cursor box last drawn into each video buffer */
static bool         s_fbReady = false;

static void fbReset() {            /* force a full blit into every buffer */
    for (int i = 0; i < kFbSlots; ++i) { s_fbDrawn[i] = -1; s_fbCursor[i] = Common::Rect(); }
    for (int i = 0; i < kFbHist; ++i)  { s_fbBox[i] = Common::Rect(); s_fbFull[i] = false; }
    s_fbReady = true;
}
static inline void fbMarkBox(const Common::Rect &r) {
    if (!s_fbReady) fbReset();
    if (r.isEmpty()) return;
    int s = (int)(s_fbFrame % kFbHist);
    if (s_fbBox[s].isEmpty()) s_fbBox[s] = r; else s_fbBox[s].extend(r);
}
static inline void fbMarkFull() {
    if (!s_fbReady) fbReset();
    s_fbFull[(int)(s_fbFrame % kFbHist)] = true;
}

void OpenFPGAGraphicsManager::copyRectToScreen(const void *buf, int pitch,
                                                int x, int y, int w, int h) {
    const byte *src = (const byte *)buf;

    /* Clip */
    if (x < 0) { src -= x; w += x; x = 0; }
    if (y < 0) { src -= y * pitch; h += y; y = 0; }
    if (x + w > (int)_screenW) w = _screenW - x;
    if (y + h > (int)_screenH) h = _screenH - y;
    if (w <= 0 || h <= 0) return;

    byte *dst = _screenBuf + y * _screenW + x;
    if (x == 0 && (uint)w == _screenW && pitch == (int)_screenW) {
        /* Full-width, source rows contiguous at our stride: one memcpy for the
         * whole span (room loads / palMorph / transitions / full-frame VMD go
         * from _screenH memcpy calls to one). */
        memcpy(dst, src, (size_t)h * _screenW);
    } else {
        for (int row = 0; row < h; row++) {
            memcpy(dst, src, w);
            dst += _screenW;
            src += pitch;
        }
    }
    fbMarkBox(Common::Rect(x, y, x + w, y + h));
    _screenDirty = true;
}

Graphics::Surface *OpenFPGAGraphicsManager::lockScreen() {
    _frameSurface.init(_screenW, _screenH, _screenW,
                       _screenBuf, Graphics::PixelFormat::createFormatCLUT8());
    return &_frameSurface;
}

void OpenFPGAGraphicsManager::unlockScreen() {
    fbMarkFull();   /* engine wrote the locked surface directly -- extent unknown */
    _screenDirty = true;
}

void OpenFPGAGraphicsManager::fillScreen(uint32 col) {
    memset(_screenBuf, col & 0xFF, _screenW * _screenH);
    fbMarkFull();
    _screenDirty = true;
}

void OpenFPGAGraphicsManager::fillScreen(const Common::Rect &r, uint32 col) {
    int top = r.top < 0 ? 0 : r.top;
    int left = r.left < 0 ? 0 : r.left;
    int bottom = r.bottom > (int)_screenH ? (int)_screenH : r.bottom;
    int right = r.right > (int)_screenW ? (int)_screenW : r.right;
    for (int y = top; y < bottom; y++) {
        for (int x = left; x < right; x++) {
            _screenBuf[y * _screenW + x] = col & 0xFF;
        }
    }
    fbMarkBox(Common::Rect(left, top, right, bottom));
    _screenDirty = true;
}

void OpenFPGAGraphicsManager::ensureGpuReady() {
    if (_gpuReady)
        return;

    of_gpu_init();
    _videoBufIdx = of_video_acquire_next(-1, 0);
    _videoFence = 0;
    _gpuCleanMask = 0;
    _gpuReady = true;
}

uint8_t *OpenFPGAGraphicsManager::acquireFrameBuffer() {
    ensureGpuReady();
    if (_videoBufIdx < 0)
        return of_video_surface();

    uint8_t *fb = of_video_buffer_addr(_videoBufIdx);
    if (!(_gpuCleanMask & (1u << _videoBufIdx))) {
        of_cache_flush_range(fb, getFramebufferBytes());
        _gpuCleanMask |= (1u << _videoBufIdx);
    }
    return fb;
}

bool OpenFPGAGraphicsManager::waitGpuFenceBounded(uint32 token) {
    /* of_gpu_wait() spins 50M iterations (~5 s) and then __builtin_trap()s,
     * which crashes the whole machine whenever the platform menu freezes the
     * display.  A healthy border clear retires in microseconds, so a much
     * smaller budget never trips on a real frame yet lets us bail long before
     * the trap.  ~8M ≈ 0.8 s at 100 MHz with a ~10-cycle body: comfortably
     * above any legitimate frame, comfortably below the SDK's hang threshold.
     * The one-time stall it costs on menu-open is hidden behind the menu. */
    uint32_t spins = 8000000u;
    while (!of_gpu_fence_reached(token)) {
        if (--spins == 0)
            return false;
    }
    return true;
}

bool OpenFPGAGraphicsManager::gpuStallActive() {
    if (!_gpuStalled)
        return false;

    /* Recovery is probe-driven, NOT fence-driven.  Waiting on _gpuStallToken
     * assumes that particular fence still retires once the display returns --
     * an assumption about the stalled GPU's queue that cannot be verified from
     * here, and if it is wrong the latch sticks forever (picture frozen, audio
     * still running, restart the only way out).  of_gpu_can_emit() asks the
     * question that actually matters -- can a command be issued right now
     * without blocking -- using nothing but live register reads, so recovery
     * cannot depend on a guess.
     *
     * This MUST be driven from a path that runs on every frame.  Recovery used
     * to live in clearFrameBorders(), which only runs on full-surface blits --
     * during ordinary dirty-rect gameplay it is never called. */
    if (!of_gpu_can_emit(kGpuProbeBytes)) {
        _gpuStallHold = kGpuStallHoldFrames;
        return true;
    }
    if (_gpuStallHold) {
        --_gpuStallHold;
        return true;
    }
    _gpuStalled = false;
    return false;
}

void OpenFPGAGraphicsManager::clearFrameBorders(uint8_t *fb, uint fbW,
                                                uint fbH, uint fbStride,
                                                int xOff, int yOff,
                                                uint copyW, uint copyH) {
    if (fb)
        gpuStallActive();

    /* CPU fallback: GPU never came up, or it is stalled and we must not emit
     * any commands.  Scrub the whole buffer; updateScreen() overwrites the
     * centre with the game frame immediately after this returns. */
    if (!_gpuReady || _gpuStalled || !fb) {
        if (fb)
            memset(fb, 0, fbStride * fbH);
        return;
    }

    /* Probe BEFORE the first emission.  waitGpuFenceBounded() only covers the
     * fence at the end of this batch; the of_gpu_set_framebuffer/clear_rect
     * calls below run through of_gpu's ring reserve, which spins ~5 s and
     * then traps -- and per its own comment the ring fills within one frame,
     * so a display stall lands there long before any fence wait.  That is the
     * window that kills the core when the menu freezes mid-emission.  Worst
     * case here is SET_FB (3 words) + 4x CLEAR_RECT (4 words each) = 19 words;
     * probe 128 bytes for headroom including the submit fence.  Ring space
     * only grows until we emit, so clearing this probe means the whole batch
     * fits. */
    if (!of_gpu_can_emit(kGpuProbeBytes)) {
        _gpuStalled = true;
        _gpuStallToken = _videoFence;
        _gpuStallHold = kGpuStallHoldFrames;
        memset(fb, 0, fbStride * fbH);
        return;
    }

    const uint32_t fbAddr = (uint32_t)(uintptr_t)fb;
    bool issued = false;
    of_gpu_set_framebuffer(fbAddr, fbStride);

    if (yOff > 0) {
        of_gpu_clear_rect(fbAddr, fbW, yOff, 0);
        issued = true;
    }

    const int bottomY = yOff + (int)copyH;
    if (bottomY < (int)fbH) {
        of_gpu_clear_rect(fbAddr + (uint32_t)bottomY * fbStride,
                          fbW, fbH - bottomY, 0);
        issued = true;
    }

    if (copyH != 0 && xOff > 0) {
        of_gpu_clear_rect(fbAddr + (uint32_t)yOff * fbStride,
                          xOff, copyH, 0);
        issued = true;
    }

    const int rightX = xOff + (int)copyW;
    if (copyH != 0 && rightX < (int)fbW) {
        of_gpu_clear_rect(fbAddr + (uint32_t)yOff * fbStride + rightX,
                          fbW - rightX, copyH, 0);
        issued = true;
    }

    if (issued) {
        const uint32_t token = of_gpu_submit();
        if (!waitGpuFenceBounded(token)) {
            /* GPU went dark mid-frame (menu opened while we were emitting).
             * Latch the stall, stop here, and scrub the borders on the CPU so
             * the frame is not left half-cleared.  presentFrame() will skip
             * the flip; we resume once `token` finally retires. */
            _gpuStalled = true;
            _gpuStallToken = token;
            _gpuStallHold = kGpuStallHoldFrames;
            memset(fb, 0, fbStride * fbH);
        }
    }
}

void OpenFPGAGraphicsManager::presentFrame() {
    /* While the GPU is stalled (menu open) emit nothing: a flip command would
     * pile into a ring the frozen GPU never drains, and acquire_next() would
     * block on a fence that never retires.  The menu owns the screen anyway;
     * the first live frame after recovery presents normally.
     *
     * This is the every-frame path, so it is what drives stall recovery --
     * see gpuStallActive(). */
    if (gpuStallActive())
        return;

    if (_gpuReady && _videoBufIdx >= 0) {
        /* Early stall detection.  Waiting for of_gpu_can_emit() to fail means
         * waiting for the ring to FILL, and a 16 KB ring holds over a thousand
         * flip commands -- which the GPU then retires one per vsync once the
         * display returns.  A short menu visit therefore replayed as tens of
         * seconds of frozen picture while the backlog drained, looking for all
         * the world like a hang (audio unaffected, input apparently dead
         * because nothing rendered).  A live display retires a flip within a
         * frame or two, so a fence still outstanding across kFlipStallFrames
         * consecutive presents means the display has stopped consuming: latch
         * now, having queued a handful of flips instead of a ring full. */
        if (_videoFence && !of_gpu_fence_reached(_videoFence)) {
            if (++_flipStallFrames >= kFlipStallFrames) {
                _gpuStalled = true;
                _gpuStallToken = _videoFence;
                _gpuStallHold = kGpuStallHoldFrames;
                _flipStallFrames = 0;
                return;
            }
        } else {
            _flipStallFrames = 0;
        }

        /* Backstop: the ring is genuinely full (a stall that outran the
         * detector above).  Never emit into it -- that is of_gpu's fatal
         * ring-space spin. */
        if (!of_gpu_can_emit(kGpuProbeBytes)) {
            _gpuStalled = true;
            _gpuStallToken = _videoFence;
            _gpuStallHold = kGpuStallHoldFrames;
            return;
        }
        _videoFence = of_gpu_flip_to(_videoBufIdx);
        of_gpu_kick();
        _videoBufIdx = of_video_acquire_next(_videoBufIdx, _videoFence);
    } else {
        of_video_flush();
        of_video_flip();
    }
}

void OpenFPGAGraphicsManager::updateScreen() {
    /* Stamp the engine-present time so presentCursor() knows the game is
     * actively redrawing and can skip its own (redundant, GPU-contending) flip. */
    _lastEnginePresentMs = of_time_ms();
    presentFrameInternal();
}

void OpenFPGAGraphicsManager::presentFrameInternal() {
    /* The engine is presenting a real frame now -- let initSize() blank
     * normally again (this frame replaces the splash on screen).  initSize()
     * deliberately SKIPS the framebuffer-mode switch while the splash is up (to
     * keep the boot logo intact during the slow load), so the game's real
     * surface mode is programmed HERE, exactly once, at the splash->game
     * handoff -- this is what lets a 640x480 SCI32 game step the framebuffer up
     * from the 320x240 splash.  The blit just below fills the new surface. */
    if (_splashActive) {
        _splashActive = false;
        configureFramebufferMode(_screenW, _screenH);
        fbReset();   /* mode just changed under us: every buffer is stale -> full blit */
    }

    /* Pump audio before and after presentation; the frame copy/flip can stall
     * long enough to drain the 21 ms audio FIFO.  Advance the MIDI PARSER too,
     * not just the mixer: during a screen transition the engine spins
     * updateScreen() per frame without reaching delayMillis/pollEvent, so
     * without this the held notes keep sounding but the MELODY freezes -- the
     * residual "hiccup" between screens.  The parser is s_inProc-guarded; the
     * old "no MIDI recursion" caveat predates that guard. */
    extern void openfpga_midi_pump_pending(void);
    extern void openfpga_mixer_pump_only(void);
    openfpga_midi_pump_pending();
    openfpga_mixer_pump_only();

    if (_paletteDirty) {
        uint32_t pal32[256];
        for (int i = 0; i < 256; i++) {
            pal32[i] = ((uint32_t)_palette[i*3]     << 16) |
                       ((uint32_t)_palette[i*3 + 1] <<  8) |
                        (uint32_t)_palette[i*3 + 2];
        }
        if (_keypadMode || _vkbd.visible)
            pal32[255] = 0x00FFFFFF; /* reserve white ink for the keypad legend / keyboard */
        if (_vkbd.visible)
            pal32[254] = 0x00000000; /* ...and black for the keyboard panel */
        of_video_palette_bulk(pal32, 256);
        _paletteDirty = false;
    }

    uint8_t *fb = acquireFrameBuffer();
    uint fbW, fbH, fbStride;
    getFramebufferMode(fbW, fbH, fbStride);

    int xOff = ((int)fbW - (int)_screenW) / 2;
    int yOff = ((int)fbH - (int)_screenH) / 2;
    if (xOff < 0) xOff = 0;
    if (yOff < 0) yOff = 0;
    uint copyW = _screenW;
    uint copyH = _screenH;
    if (copyW > fbW) copyW = fbW;
    if (copyH > fbH) copyH = fbH;

    if (!s_fbReady) fbReset();
    const int idx = _videoBufIdx;

    /* Current cursor box (surface coords). The cursor is composited onto the
     * framebuffer (not into _screenBuf), so on a partial blit we must refresh
     * the bg under BOTH this buffer's previously-drawn cursor (to erase it) and
     * the new position, and flush those rows. */
    Common::Rect curCursor;
    if (_cursorVisible && _cursorW > 0 && _cursorH > 0) {
        int cx = _cursorX - _cursorHotX;
        int cy = _cursorY - _cursorHotY;
        curCursor = Common::Rect(cx, cy, cx + (int)_cursorW, cy + (int)_cursorH);
        curCursor.clip(Common::Rect(0, 0, (int)copyW, (int)copyH));
    }

    /* Decide full-surface vs bounding-box blit for THIS buffer. */
    bool full = false;
    Common::Rect box;   /* empty == nothing changed since this buffer was drawn */
    if (idx < 0 || idx >= kFbSlots ||
        ((_keypadMode || _vkbd.visible) && !_splashActive)) {
        full = true;                       /* no GPU buffer / keypad or keyboard overlay -> whole frame */
    } else {
        const int32 last = s_fbDrawn[idx];
        if (last < 0 || ((int32)s_fbFrame - last) >= kFbHist) {
            full = true;                   /* first use / history too shallow */
        } else {
            for (uint32 f = (uint32)last + 1; f <= s_fbFrame; ++f) {
                const int s = (int)(f % kFbHist);
                if (s_fbFull[s]) { full = true; break; }
                if (!s_fbBox[s].isEmpty()) {
                    if (box.isEmpty()) box = s_fbBox[s]; else box.extend(s_fbBox[s]);
                }
            }
        }
    }

    if (!full) {
        if (idx >= 0 && idx < kFbSlots && !s_fbCursor[idx].isEmpty()) {
            if (box.isEmpty()) box = s_fbCursor[idx]; else box.extend(s_fbCursor[idx]);
        }
        if (!curCursor.isEmpty()) {
            if (box.isEmpty()) box = curCursor; else box.extend(curCursor);
        }
        box.clip(Common::Rect(0, 0, (int)copyW, (int)copyH));
    }

    if (full) {
        clearFrameBorders(fb, fbW, fbH, fbStride, xOff, yOff, copyW, copyH);
        for (uint y = 0; y < copyH; ++y) {
            memcpy(fb + (y + yOff) * fbStride + xOff,
                   _screenBuf + y * _screenW,
                   copyW);
        }
    } else if (!box.isEmpty()) {
        for (int y = box.top; y < box.bottom; ++y) {
            memcpy(fb + (uint)(y + yOff) * fbStride + xOff + box.left,
                   _screenBuf + (uint)y * _screenW + box.left,
                   (uint)box.width());
        }
    }
    /* else: this buffer already holds the current frame -- nothing to copy. */

    if (_cursorVisible)
        drawCursor(fb, fbW, fbH, fbStride, xOff, yOff, copyW, copyH);

    if (_keypadMode && !_splashActive)
        drawKeypadLegend(fb, fbW, fbH, fbStride);
    if (_vkbd.visible && !_splashActive) {
        updateVkbdDimTable();
        drawVirtualKeyboard(fb, fbW, fbH, fbStride, xOff, yOff, copyW, copyH);
    }

    /* Flush only the rows we touched (full rows of the dirty box; the cursor was
     * folded into the box above).  GPU reads cached SDRAM, so unflushed writes
     * would not be presented. */
    if (full) {
        of_cache_flush_range(fb, fbStride * fbH);
    } else if (!box.isEmpty()) {
        of_cache_flush_range(fb + (uint)(box.top + yOff) * fbStride,
                             (uint)box.height() * fbStride);
    }

    if (idx >= 0 && idx < kFbSlots) {
        s_fbDrawn[idx]  = (int32)s_fbFrame;
        s_fbCursor[idx] = curCursor;
    }

    presentFrame();
    _screenDirty = false;

    /* Advance the frame counter and clear the slot that becomes the new current
     * frame's accumulator (it last held a frame kFbHist ago, now safe to reuse). */
    s_fbFrame++;
    const int ns = (int)(s_fbFrame % kFbHist);
    s_fbBox[ns] = Common::Rect();
    s_fbFull[ns] = false;

    extern void openfpga_midi_pump_pending(void);
    extern void openfpga_mixer_pump_only(void);
    extern void openfpga_audiocd_pump(void);
    openfpga_midi_pump_pending();
    /* Full CDDA pump HERE, right after the flip is queued: the next engine
     * present is at least a frame away, so this is where the batched CD-audio
     * refill (a few large blocking bridge reads, ~5x/s) can run without
     * delaying a frame. */
    openfpga_audiocd_pump();
    openfpga_mixer_pump_only();
}

void OpenFPGAGraphicsManager::presentCursor() {
    /* Nothing to smooth before the first real frame (splash still owns the
     * screen, and a present would prematurely switch the framebuffer mode) or
     * while the cursor is hidden. */
    if (_splashActive || !_cursorVisible)
        return;
    /* If the engine itself presented very recently it is actively redrawing, and
     * its own frame already shows the cursor at its current (serviceInput-moved)
     * position -- adding a second flip here would just double the present rate
     * and starve the audio pump (the talkie-speech stutter).  Only present when
     * the game has gone quiet (static room, or stuck in a long non-yielding
     * load/render), which is exactly when the cursor would otherwise freeze. */
    if ((uint32)(of_time_ms() - _lastEnginePresentMs) < 30u)
        return;
    /* Only the cursor moved, so the dirty-rect blit is just the cursor box. */
    presentFrameInternal();
}

void OpenFPGAGraphicsManager::setKeypadMode(bool on) {
    if (on != _keypadMode) {
        _keypadMode = on;
        /* Re-upload the palette so the reserved white ink (index 255) is
         * asserted on entry and the game's real index 255 restored on exit.
         * Every video buffer may hold legend pixels: force full blits so the
         * exit repaints them from _screenBuf instead of leaving a stale strip. */
        _paletteDirty = true;
        fbReset();
    }
}

void OpenFPGAGraphicsManager::setVirtualKeyboard(const OpenFPGAVkbdView &view) {
    const bool toggled = view.visible != _vkbd.visible;
    _vkbd = view;
    if (toggled) {
        /* Palette entries 254/255 are borrowed while the keyboard is up:
         * re-upload on both edges.  And every video buffer may hold keyboard
         * pixels, so force full blits until each has been repainted. */
        _paletteDirty = true;
        fbReset();
        if (view.visible) {                /* fresh dim table, no rate limit */
            _vkbdDimDirty = true;
            _vkbdDimBuiltMs = 0;
        }
    }
}

void OpenFPGAGraphicsManager::presentOverlay() {
    if (_splashActive)
        return;
    /* Same deferral as presentCursor(): a recent engine present means the
     * game is redrawing and its next frame carries the change anyway. */
    if ((uint32)(of_time_ms() - _lastEnginePresentMs) < 30u)
        return;
    presentFrameInternal();
}

void OpenFPGAGraphicsManager::drawKeypadLegend(uint8_t *fb, uint fbW, uint fbH,
                                               uint fbStride) const {
    const Graphics::Font *font =
        Graphics::FontManager::instance().getFontByUsage(Graphics::FontManager::kConsoleFont);
    if (!font)
        return;

    const int fh = font->getFontHeight();          /* 8 px for the console font */
    const int line2Y = (int)fbH - fh - 1;
    const int line1Y = line2Y - fh;
    if (line1Y < 1)
        return;

    /* Black background strip behind the two rows for legibility. */
    int top = line1Y - 1;
    if (top < 0) top = 0;
    for (int y = top; y < (int)fbH; ++y)
        memset(fb + (uint)y * fbStride, 0, fbW);

    Graphics::Surface surf;
    surf.init((int16)fbW, (int16)fbH, (int16)fbStride, fb,
              Graphics::PixelFormat::createFormatCLUT8());

    static const char *kLine1 =
        "ANSWER: A=a B=b X=c Y=d    digits 1-4=up/dn/lt/rt";
    static const char *kLine2 = "START=Enter   SELECT=exit keypad";

    /* Index 255 is forced to white in updateScreen()'s palette upload. */
    font->drawString(&surf, kLine1, 2, line1Y, (int)fbW, 255, Graphics::kTextAlignLeft);
    font->drawString(&surf, kLine2, 2, line2Y, (int)fbW, 255, Graphics::kTextAlignLeft);
}

/* ── On-screen keyboard layout ──────────────────────────────────────
 * Four rows of twelve keys, unshifted and shifted; the last key of the bottom
 * row is Space (drawn "SPC").  Backspace / Enter / Space / Shift / Caps live
 * on the controller (see the legend) so the grid stays a plain character map.
 * The unshifted characters double as their ScummVM keycodes (KEYCODE_a == 'a',
 * KEYCODE_1 == '1', KEYCODE_MINUS == '-', ...), which is what lets a typed key
 * be reported exactly like the dock keyboard path does. */
static const int kVkbdRows = 4;
static const int kVkbdCols = 12;
static const char *const kVkbdKeys[kVkbdRows] = {
    "1234567890-=",
    "qwertyuiop[]",
    "asdfghjkl;'\\",
    "zxcvbnm,./` ",
};
static const char *const kVkbdKeysShift[kVkbdRows] = {
    "!@#$%^&*()_+",
    "QWERTYUIOP{}",
    "ASDFGHJKL:\"|",
    "ZXCVBNM<>?~ ",
};

/* Character a key produces: letters follow shift XOR caps, everything else
 * follows shift alone (caps lock does not turn '1' into '!'). */
static char vkbdKeyChar(int row, int col, bool shift, bool caps) {
    const char base = kVkbdKeys[row][col];
    const bool isLetter = (base >= 'a' && base <= 'z');
    const bool upper = isLetter ? (shift != caps) : shift;
    return upper ? kVkbdKeysShift[row][col] : base;
}

void OpenFPGAGraphicsManager::updateVkbdDimTable() {
    if (!_vkbdDimDirty)
        return;
    const uint32 now = of_time_ms();
    /* The nearest-colour search below is 256x255 distance tests -- a few ms on
     * the soft core.  Palette-cycling rooms rewrite the palette every frame,
     * so rebuild at most every 250 ms and let the dim lag a little instead. */
    if (_vkbdDimBuiltMs && (uint32)(now - _vkbdDimBuiltMs) < 250u)
        return;
    _vkbdDimDirty = false;
    _vkbdDimBuiltMs = now ? now : 1;

    /* Work from the DISPLAYED colours: 254/255 are forced black/white while
     * the keyboard is up (see the palette upload in presentFrameInternal). */
    uint8 r[256], g[256], b[256];
    for (int i = 0; i < 256; ++i) {
        r[i] = _palette[i * 3];
        g[i] = _palette[i * 3 + 1];
        b[i] = _palette[i * 3 + 2];
    }
    r[254] = g[254] = b[254] = 0;
    r[255] = g[255] = b[255] = 255;

    for (int i = 0; i < 256; ++i) {
        /* Target: this entry at 40% brightness. */
        const int tr = r[i] * 2 / 5, tg = g[i] * 2 / 5, tb = b[i] * 2 / 5;
        int best = 254, bestD = 0x7fffffff;
        for (int j = 0; j < 255; ++j) {                 /* 255 (white) is never a dim */
            const int dr = r[j] - tr, dg = g[j] - tg, db = b[j] - tb;
            const int d = dr * dr + dg * dg + db * db;
            if (d < bestD) { bestD = d; best = j; }
        }
        /* Accept only a candidate clearly darker than the source (<= 70% of
         * its luma).  16-colour palettes have no dark ramp, so their entries
         * fall back to black rather than a wrong bright hue -- the panel must
         * never brighten what is behind it, or the white labels lose contrast. */
        const int srcL = r[i] * 3 + g[i] * 6 + b[i];
        const int dstL = r[best] * 3 + g[best] * 6 + b[best];
        _vkbdDim[i] = (dstL * 10 <= srcL * 7) ? (uint8)best : (uint8)254;
    }
}

void OpenFPGAGraphicsManager::drawVirtualKeyboard(uint8_t *fb, uint fbW, uint fbH,
                                                  uint fbStride, int xOff, int yOff,
                                                  uint clipW, uint clipH) const {
    /* Console font (5x8) on the 320-wide panel; the big built-in GUI font on
     * the 640-wide SCI32 framebuffer so labels stay legible at 2x pixels. */
    const bool hires = fbW >= 640;
    const Graphics::Font *font = Graphics::FontManager::instance().getFontByUsage(
        hires ? Graphics::FontManager::kBigGUIFont : Graphics::FontManager::kConsoleFont);
    if (!font)
        return;

    const int fh       = font->getFontHeight();
    const int cellH    = fh + (hires ? 8 : 4);
    const int cellW    = (int)fbW / kVkbdCols;
    const int gridX    = ((int)fbW - cellW * kVkbdCols) / 2;
    const int legendH  = fh + 2;
    const int panelH   = 1 + kVkbdRows * cellH + legendH;
    const int panelTop = (int)fbH - panelH;
    if (panelTop < 0 || cellW < 4)
        return;

    /* Index 254 = black, 255 = white ink; both are forced in the palette
     * upload while the keyboard is visible.  The panel shows the game through
     * it dimmed: every pixel inside the game-surface region is remapped via
     * _vkbdDim[].  The letterbox borders are solid black instead -- those rows
     * are cleared by the GPU and never read back through the CPU cache. */
    const uint8 kInk = 255, kBg = 254;
    int surfL = xOff, surfR = xOff + (int)clipW;
    const int surfT = yOff, surfB = yOff + (int)clipH;
    if (surfL < 0) surfL = 0;
    if (surfR > (int)fbW) surfR = (int)fbW;
    for (int y = panelTop; y < (int)fbH; ++y) {
        uint8_t *row = fb + (uint)y * fbStride;
        if (y >= surfT && y < surfB && surfL < surfR) {
            if (surfL > 0)
                memset(row, kBg, (size_t)surfL);
            for (int x = surfL; x < surfR; ++x)
                row[x] = _vkbdDim[row[x]];
            if (surfR < (int)fbW)
                memset(row + surfR, kBg, (size_t)((int)fbW - surfR));
        } else {
            memset(row, kBg, fbW);
        }
    }
    memset(fb + (uint)panelTop * fbStride, kInk, fbW);   /* top rule */

    Graphics::Surface surf;
    surf.init((int16)fbW, (int16)fbH, (int16)fbStride, fb,
              Graphics::PixelFormat::createFormatCLUT8());

    const int gridTop = panelTop + 1;
    for (int r = 0; r < kVkbdRows; ++r) {
        for (int c = 0; c < kVkbdCols; ++c) {
            const int x = gridX + c * cellW;
            const int y = gridTop + r * cellH;
            const bool hot = (r == _vkbd.row && c == _vkbd.col);
            if (hot) {
                for (int yy = y + 1; yy < y + cellH - 1; ++yy)
                    memset(fb + (uint)yy * fbStride + x + 1, kInk, cellW - 2);
            }
            const char ch = vkbdKeyChar(r, c, _vkbd.shift, _vkbd.caps);
            char label[4] = { ch, 0, 0, 0 };
            if (ch == ' ') {
                label[0] = 'S'; label[1] = 'P'; label[2] = 'C';
            }
            font->drawString(&surf, label, x, y + (cellH - fh) / 2, cellW,
                             hot ? kBg : kInk, Graphics::kTextAlignCenter);
        }
    }

    /* Labels already show the case/symbol a key will type, so shift and caps
     * need no separate indicator. */
    static const char *kLegend =
        "A=type B=bksp X=enter Y=space L=shift R=caps SELECT=close";
    font->drawString(&surf, kLegend, 2, gridTop + kVkbdRows * cellH + 1,
                     (int)fbW - 4, kInk, Graphics::kTextAlignCenter);
}

void OpenFPGAGraphicsManager::showSplash() {
    /* Render the logo through the SAME path the engine uses for every frame
     * (updateScreen), which is known to apply the palette correctly -- the
     * earlier hand-rolled path showed a yellow screen because the palette did
     * not latch on the very first present after of_gpu_init.  Stage the logo as
     * an 8-bit "screen" + palette, then cycle updateScreen a few times so the
     * palette latches across the triple buffer.  The engine resets the screen
     * size + buffer + palette on its first real frame, replacing this. */
    _screenW = SPLASH_W;
    _screenH = SPLASH_H;

    /* Draw the logo a little smaller than full-screen: nearest-neighbor
     * downscale into a centered region and fill the surround with the logo's
     * background color (top-left corner pixel).  Tweak SPLASH_NUM/DEN to
     * resize -- 4/5 = 80%. */
    const int SPLASH_NUM = 4, SPLASH_DEN = 5;
    const int dstW = SPLASH_W * SPLASH_NUM / SPLASH_DEN;
    const int dstH = SPLASH_H * SPLASH_NUM / SPLASH_DEN;
    const int xOff = (SPLASH_W - dstW) / 2;
    const int yOff = (SPLASH_H - dstH) / 2;
    memset(_screenBuf, SPLASH_PIX[0], SPLASH_W * SPLASH_H);
    for (int dy = 0; dy < dstH; ++dy) {
        const uint8_t *srcRow = SPLASH_PIX + (dy * SPLASH_H / dstH) * SPLASH_W;
        uint8_t *dstRow = _screenBuf + (yOff + dy) * SPLASH_W + xOff;
        for (int dx = 0; dx < dstW; ++dx)
            dstRow[dx] = srcRow[dx * SPLASH_W / dstW];
    }

    for (int i = 0; i < 256; i++) {
        _palette[i * 3]     = (uint8_t)(SPLASH_PAL[i] >> 16);
        _palette[i * 3 + 1] = (uint8_t)(SPLASH_PAL[i] >> 8);
        _palette[i * 3 + 2] = (uint8_t)(SPLASH_PAL[i]);
    }
    for (int n = 0; n < 3; n++) {
        _paletteDirty = true;
        updateScreen();
    }
    /* Armed only after our own updateScreen() calls above, so the next
     * updateScreen() (the engine's first real frame) is what disarms it. */
    _splashActive = true;
}

Graphics::PixelFormat OpenFPGAGraphicsManager::getOverlayFormat() const {
    return Graphics::PixelFormat(2, 5, 6, 5, 0, 11, 5, 0, 0);
}

bool OpenFPGAGraphicsManager::showMouse(bool visible) {
    bool prev = _cursorVisible;
    _cursorVisible = visible;
    _screenDirty = true;
    return prev;
}

void OpenFPGAGraphicsManager::warpMouse(int x, int y) {
    _cursorX = x;
    _cursorY = y;
    _screenDirty = true;
}

void OpenFPGAGraphicsManager::setMouseCursor(const void *buf, uint w, uint h,
                                              int hotspotX, int hotspotY,
                                              uint32 keycolor, bool dontScale,
                                              const Graphics::PixelFormat *format,
                                              const byte *mask) {
    _cursorW = (w > 64) ? 64 : w;
    _cursorH = (h > 64) ? 64 : h;
    _cursorHotX = hotspotX;
    _cursorHotY = hotspotY;
    _cursorKeycolor = keycolor;

    const byte *src = (const byte *)buf;
    for (uint row = 0; row < _cursorH; row++)
        memcpy(_cursorData + row * 64, src + row * w, _cursorW);

    _screenDirty = true;
}

void OpenFPGAGraphicsManager::moveMouse(int dx, int dy) {
    _cursorX += dx;
    _cursorY += dy;
    if (_cursorX < 0) _cursorX = 0;
    if (_cursorY < 0) _cursorY = 0;
    if (_cursorX >= (int16)_screenW) _cursorX = _screenW - 1;
    if (_cursorY >= (int16)_screenH) _cursorY = _screenH - 1;
    _screenDirty = true;
}

void OpenFPGAGraphicsManager::drawCursor(uint8_t *dst, uint fbW, uint fbH,
                                         uint fbStride, int xOff, int yOff,
                                         uint clipW, uint clipH) const {
    if (!_cursorVisible || _cursorW == 0 || _cursorH == 0)
        return;

    int cx = _cursorX - _cursorHotX + xOff;
    int cy = _cursorY - _cursorHotY + yOff;

    /* Clip to the game-surface region [xOff, xOff+clipW) x [yOff, yOff+clipH),
     * NOT the full framebuffer: the erase logic in updateScreen restores
     * background from _screenBuf, which only covers the surface.  Pixels
     * painted into the letterbox borders (e.g. a 320x200 game centered in a
     * 320x240 mode) could never be erased -- the "cursor trail at the bottom
     * of the screen" in KQ6.  Also keeps s_fbCursor (surface-clipped) an
     * exact record of what was drawn. */
    int minX = xOff, maxX = xOff + (int)clipW;
    int minY = yOff, maxY = yOff + (int)clipH;
    if (maxX > (int)fbW) maxX = (int)fbW;
    if (maxY > (int)fbH) maxY = (int)fbH;

    for (uint row = 0; row < _cursorH; row++) {
        int sy = cy + (int)row;
        if (sy < minY || sy >= maxY) continue;
        for (uint col = 0; col < _cursorW; col++) {
            int sx = cx + (int)col;
            if (sx < minX || sx >= maxX) continue;
            uint8_t px = _cursorData[row * 64 + col];
            if (px != (_cursorKeycolor & 0xFF))
                dst[sy * fbStride + sx] = px;
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════
 * OSystem_OpenFPGA
 * ═══════════════════════════════════════════════════════════════════ */

namespace {

struct PocketKeyBinding {
    bool configured;
    Common::KeyCode keycode;
    uint16 ascii;
};

struct PocketKeyName {
    const char *name;
    Common::KeyCode keycode;
    uint16 ascii;
};

static const PocketKeyName kPocketKeyNames[] = {
    { "enter",     Common::KEYCODE_RETURN,     Common::ASCII_RETURN },
    { "return",    Common::KEYCODE_RETURN,     Common::ASCII_RETURN },
    { "escape",    Common::KEYCODE_ESCAPE,     Common::ASCII_ESCAPE },
    { "esc",       Common::KEYCODE_ESCAPE,     Common::ASCII_ESCAPE },
    { "space",     Common::KEYCODE_SPACE,      Common::ASCII_SPACE },
    { "tab",       Common::KEYCODE_TAB,        Common::ASCII_TAB },
    { "backspace", Common::KEYCODE_BACKSPACE,  Common::ASCII_BACKSPACE },

    { "period",    Common::KEYCODE_PERIOD,      '.' },
    { "dot",       Common::KEYCODE_PERIOD,      '.' },
    { "comma",     Common::KEYCODE_COMMA,       ',' },
    { "minus",     Common::KEYCODE_MINUS,       '-' },
    { "equals",    Common::KEYCODE_EQUALS,      '=' },
    { "slash",     Common::KEYCODE_SLASH,       '/' },
    { "semicolon", Common::KEYCODE_SEMICOLON,   ';' },

    { "delete",    Common::KEYCODE_DELETE,      127 },
    { "insert",    Common::KEYCODE_INSERT,      0 },
    { "home",      Common::KEYCODE_HOME,        0 },
    { "end",       Common::KEYCODE_END,         0 },
    { "pageup",    Common::KEYCODE_PAGEUP,      0 },
    { "pagedown",  Common::KEYCODE_PAGEDOWN,    0 },

    { "up",        Common::KEYCODE_UP,          0 },
    { "down",      Common::KEYCODE_DOWN,        0 },
    { "left",      Common::KEYCODE_LEFT,        0 },
    { "right",     Common::KEYCODE_RIGHT,       0 },

    { "f1",        Common::KEYCODE_F1,          Common::ASCII_F1 },
    { "f2",        Common::KEYCODE_F2,          Common::ASCII_F2 },
    { "f3",        Common::KEYCODE_F3,          Common::ASCII_F3 },
    { "f4",        Common::KEYCODE_F4,          Common::ASCII_F4 },
    { "f5",        Common::KEYCODE_F5,          Common::ASCII_F5 },
    { "f6",        Common::KEYCODE_F6,          Common::ASCII_F6 },
    { "f7",        Common::KEYCODE_F7,          Common::ASCII_F7 },
    { "f8",        Common::KEYCODE_F8,          Common::ASCII_F8 },
    { "f9",        Common::KEYCODE_F9,          Common::ASCII_F9 },
    { "f10",       Common::KEYCODE_F10,         Common::ASCII_F10 },
    { "f11",       Common::KEYCODE_F11,         Common::ASCII_F11 },
    { "f12",       Common::KEYCODE_F12,         Common::ASCII_F12 }
};

static PocketKeyBinding parsePocketKeyBinding(const Common::String &value) {
    PocketKeyBinding binding = {
        false,
        Common::KEYCODE_INVALID,
        0
    };

    Common::String key = value;
    key.toLowercase();
    key.trim();

    if (key.empty() || key == "none")
        return binding;

    const Common::String keyboardPrefix = "keyboard:";
    if (key.hasPrefix(keyboardPrefix))
        key = key.substr(keyboardPrefix.size());

    if (key.size() == 1) {
        const char ch = key[0];

        if (ch >= '0' && ch <= '9') {
            binding.configured = true;
            binding.keycode = static_cast<Common::KeyCode>(
                Common::KEYCODE_0 + (ch - '0'));
            binding.ascii = ch;
            return binding;
        }

        if (ch >= 'a' && ch <= 'z') {
            binding.configured = true;
            binding.keycode = static_cast<Common::KeyCode>(
                Common::KEYCODE_a + (ch - 'a'));
            binding.ascii = ch;
            return binding;
        }

        for (uint i = 0;
             i < sizeof(kPocketKeyNames) / sizeof(kPocketKeyNames[0]);
             ++i) {
            if (key[0] == kPocketKeyNames[i].ascii &&
                kPocketKeyNames[i].ascii != 0) {
                binding.configured = true;
                binding.keycode = kPocketKeyNames[i].keycode;
                binding.ascii = kPocketKeyNames[i].ascii;
                return binding;
            }
        }
    }

    for (uint i = 0;
         i < sizeof(kPocketKeyNames) / sizeof(kPocketKeyNames[0]);
         ++i) {
        if (key == kPocketKeyNames[i].name) {
            binding.configured = true;
            binding.keycode = kPocketKeyNames[i].keycode;
            binding.ascii = kPocketKeyNames[i].ascii;
            return binding;
        }
    }

    return binding;
}

static PocketKeyBinding getPocketKeyBinding(const char *configKey) {
    if (!ConfMan.hasKey(configKey))
        return parsePocketKeyBinding(Common::String());

    return parsePocketKeyBinding(ConfMan.get(configKey));
}

struct PocketControlConfig {
    bool loaded;

    PocketKeyBinding selectUp;
    PocketKeyBinding selectDown;
    PocketKeyBinding selectLeft;
    PocketKeyBinding selectRight;

    PocketKeyBinding selectA;
    PocketKeyBinding selectB;
    PocketKeyBinding selectX;
    PocketKeyBinding selectY;
    PocketKeyBinding selectStart;

    PocketKeyBinding l;
    PocketKeyBinding r;

    PocketKeyBinding start;
    PocketKeyBinding a;
    PocketKeyBinding b;
    PocketKeyBinding x;
    PocketKeyBinding y;
};

static PocketControlConfig gPocketControls = {};

static void loadPocketControlConfig() {
    if (gPocketControls.loaded)
        return;

    gPocketControls.selectUp =
        getPocketKeyBinding("openfpga_control_select_up");
    gPocketControls.selectDown =
        getPocketKeyBinding("openfpga_control_select_down");
    gPocketControls.selectLeft =
        getPocketKeyBinding("openfpga_control_select_left");
    gPocketControls.selectRight =
        getPocketKeyBinding("openfpga_control_select_right");

    gPocketControls.selectA =
        getPocketKeyBinding("openfpga_control_select_a");
    gPocketControls.selectB =
        getPocketKeyBinding("openfpga_control_select_b");
    gPocketControls.selectX =
        getPocketKeyBinding("openfpga_control_select_x");
    gPocketControls.selectY =
        getPocketKeyBinding("openfpga_control_select_y");
    gPocketControls.selectStart =
        getPocketKeyBinding("openfpga_control_select_start");

    gPocketControls.l =
        getPocketKeyBinding("openfpga_control_l");
    gPocketControls.r =
        getPocketKeyBinding("openfpga_control_r");

    gPocketControls.start =
        getPocketKeyBinding("openfpga_control_start");
    gPocketControls.a =
        getPocketKeyBinding("openfpga_control_a");
    gPocketControls.b =
        getPocketKeyBinding("openfpga_control_b");
    gPocketControls.x =
        getPocketKeyBinding("openfpga_control_x");
    gPocketControls.y =
        getPocketKeyBinding("openfpga_control_y");

    gPocketControls.loaded = true;
}

int pixelsFromRate(int rate, uint32 elapsedMs, int32 &accum) {
    if (rate == 0) {
        accum = 0;
        return 0;
    }

    if ((rate > 0 && accum < 0) || (rate < 0 && accum > 0))
        accum = 0;

    accum += rate * (int32)elapsedMs;
    int pixels = accum / 1000;
    accum -= pixels * 1000;
    return pixels;
}

} // namespace

OSystem_OpenFPGA::OSystem_OpenFPGA()
    : _startTime(0), _ofGfx(nullptr),
      _mouseButtonL(false), _mouseButtonR(false), _autoDismissCounter(60),
      _ignoreInitialButtons(true), _dockKbArmed(false), _keypadMode(false),
      _engineTextInput(false), _dockKbPresent(false),
      _vkbdAutoShown(false), _vkbdDismissed(false),
      _vkbdNavX(0), _vkbdNavY(0), _vkbdNavDueMs(0), _vkbdMode(-1),
      _masterVolume(255), _musicVolume(192),
      _selectHeld(false), _selectConsumed(false),
      _lastMouseTick(0),
      _mouseAccumX(0), _mouseAccumY(0),
      _lastSyncedMouseX(-1), _lastSyncedMouseY(-1),
      _joyFiltX(0), _joyFiltY(0),
      _lastCursorServiceMs(0), _inCursorService(false) {
    memset(&_vkbd, 0, sizeof(_vkbd));
}

OSystem_OpenFPGA::~OSystem_OpenFPGA() {
}

/* Stashed OSystem instance so the free-function work pumps (openfpga_pump_during_
 * load, called from the FS read path) can service the cursor without a header
 * dependency.  Set in initBackend(). */
static OSystem_OpenFPGA *g_ofCursorSystem = nullptr;

void OSystem_OpenFPGA::initBackend() {
    /* Guard against double init (main calls us, then scummvm_main calls us again) */
    if (_ofGfx)
        return;

    g_ofCursorSystem = this;

    _startTime = of_time_ms();

    _ofGfx = new OpenFPGAGraphicsManager();
    _graphicsManager = _ofGfx;

    _mixerManager = new OpenFPGAMixerManager();
    _mixerManager->init();

    _timerManager = new DefaultTimerManager();
    _eventManager = new DefaultEventManager(this);
    _savefileManager = new OpenFPGASaveFileManager();
    _fsFactory = new OpenFPGAFilesystemFactory();

    openfpga_set_pump_managers(_timerManager, _mixerManager);

    /* Scanout refresh: leave the OS automatic render-period policy (VRR)
     * in charge -- do NOT pin a fixed V_TOTAL.  A/B tested 2026-07-16:
     * pinning OF_VIDEO_VTOTAL_61_25HZ (514 lines, ~61.3 Hz) made the dock
     * mouse visibly LESS smooth -- the ~60 Hz cursor presents beat against
     * the fixed 61.3 Hz scanout (one repeated frame ~every second), while
     * the auto policy tracks the app's flip cadence so each present scans
     * out exactly once. */

    /* Pre-set the AudioCD manager so BaseBackend::initBackend() skips
     * its DefaultAudioCDManager lazy-init.  Ours additionally streams
     * raw CDDA from a .cue/.bin pair in SearchMan -- main.cpp adds
     * the game zip before initBackend is called, so the cue is visible. */
    _audiocdManager = new OpenFPGAAudioCDManager();

    BaseBackend::initBackend();
}

// Map a USB-HID Keyboard/Keypad page (0x07) usage code to a ScummVM keycode +
// ASCII, honoring Shift for printable keys.  Returns false for usages we don't
// map (modifier keys, etc.).  Drives the dock keyboard in pollEvent().
static bool hidUsageToScummVM(uint8_t usage, bool shift,
                              Common::KeyCode &kc, uint16 &ascii) {
    char un = 0, sh = 0; // printable unshifted / shifted char (0 = not printable)

    if (usage >= 0x04 && usage <= 0x1D) {            // a..z
        un = (char)('a' + (usage - 0x04));
        sh = (char)('A' + (usage - 0x04));
    } else if (usage >= 0x1E && usage <= 0x27) {     // 1..0 number row
        static const char row[] = "1234567890";
        static const char sym[] = "!@#$%^&*()";
        un = row[usage - 0x1E];
        sh = sym[usage - 0x1E];
    } else if (usage >= 0x59 && usage <= 0x61) {     // keypad 1..9 -> plain digits
        un = sh = (char)('1' + (usage - 0x59));
    } else {
        switch (usage) {
        case 0x2D: un = '-';  sh = '_';  break;
        case 0x2E: un = '=';  sh = '+';  break;
        case 0x2F: un = '[';  sh = '{';  break;
        case 0x30: un = ']';  sh = '}';  break;
        case 0x31: un = '\\'; sh = '|';  break;
        case 0x33: un = ';';  sh = ':';  break;
        case 0x34: un = '\''; sh = '"';  break;
        case 0x35: un = '`';  sh = '~';  break;
        case 0x36: un = ',';  sh = '<';  break;
        case 0x37: un = '.';  sh = '>';  break;
        case 0x38: un = '/';  sh = '?';  break;
        case 0x2C: un = sh = ' '; break;             // Space
        case 0x62: un = sh = '0'; break;             // keypad 0
        case 0x54: un = sh = '/'; break;             // keypad / * - + .
        case 0x55: un = sh = '*'; break;
        case 0x56: un = sh = '-'; break;
        case 0x57: un = sh = '+'; break;
        case 0x63: un = sh = '.'; break;
        default: break;
        }
    }

    if (un) {
        ascii = (uint16)(uint8_t)(shift ? sh : un);
        kc = (Common::KeyCode)(uint8_t)un;           // keycode = the physical (unshifted) key
        return true;
    }

    switch (usage) {                                 // non-printable keys
    case 0x28: case 0x58: kc = Common::KEYCODE_RETURN;    ascii = Common::ASCII_RETURN; return true;
    case 0x29:            kc = Common::KEYCODE_ESCAPE;    ascii = 27;  return true;
    case 0x2A:            kc = Common::KEYCODE_BACKSPACE; ascii = 8;   return true;
    case 0x2B:            kc = Common::KEYCODE_TAB;       ascii = 9;   return true;
    case 0x4F:            kc = Common::KEYCODE_RIGHT;     ascii = 0;   return true;
    case 0x50:            kc = Common::KEYCODE_LEFT;      ascii = 0;   return true;
    case 0x51:            kc = Common::KEYCODE_DOWN;      ascii = 0;   return true;
    case 0x52:            kc = Common::KEYCODE_UP;        ascii = 0;   return true;
    case 0x49:            kc = Common::KEYCODE_INSERT;    ascii = 0;   return true;
    case 0x4A:            kc = Common::KEYCODE_HOME;      ascii = 0;   return true;
    case 0x4B:            kc = Common::KEYCODE_PAGEUP;    ascii = 0;   return true;
    case 0x4C:            kc = Common::KEYCODE_DELETE;    ascii = 127; return true;
    case 0x4D:            kc = Common::KEYCODE_END;       ascii = 0;   return true;
    case 0x4E:            kc = Common::KEYCODE_PAGEDOWN;  ascii = 0;   return true;
    default: break;
    }
    if (usage >= 0x3A && usage <= 0x45) {            // F1..F12
        kc = (Common::KeyCode)(Common::KEYCODE_F1 + (usage - 0x3A));
        ascii = 0;
        return true;
    }
    return false;
}

bool OSystem_OpenFPGA::pollEvent(Common::Event &event) {
    openfpga_drive_audio_and_timers();
    /* Commit any staged config INI (cheap no-op in the common case). */
    openfpga_config_commit_pending();

    if (popQueuedEvent(event))
        return true;

    /* All input is read in serviceInput() (also called from delayMillis() to
     * keep the cursor smooth); it pushes events onto _eventQueue, which we then
     * drain.  Keeping of_input_poll() to this one funnel is what stops the
     * delayMillis poll from stealing button-press edges from us. */
    serviceInput(false);
    /* Cursor motion may have been applied without an event (delayMillis
     * passes only move + present); queue a catch-up MOUSEMOVE if the
     * engine's last-seen position is stale. */
    syncEngineMousePos();
    return popQueuedEvent(event);
}

void OSystem_OpenFPGA::serviceInput(bool fromDelay) {
    of_input_poll();

    /* Auto-dismiss REMOVED: this fired a single blind Return ~60 polls (~2s)
     * after startup to clear ScummVM's "unknown game version" dialog.  But this
     * port forces openfpga_skip_detection, so that dialog never appears -- and
     * the stray Return instead landed mid-intro (~2.6s, during room 120/130)
     * and SKIPPED it, since SCI/AGI/SCUMM intros abort on any keypress.  (The
     * diagnostic "[ofev] chr=d" was 0x0d = Return, NOT the letter 'd'.)  If a
     * future game needs a startup dialog dismissed, gate a Return on the GUI
     * actually being active rather than firing it blindly on a timer. */

    /* ===== Dock USB keyboard =====
     * Only serviced from pollEvent (fromDelay=false).  The keyboard is read
     * through its own syscall (not of_input_poll) and the read consumes the
     * key edges; unlike the mouse below, not every consumed edge turns into a
     * queued event (the arming filter and the one-key-per-pass early return
     * below), so the extra delayMillis service passes would silently drop
     * typed characters -- and typing gains nothing from 60 Hz servicing.
     *
     * A real keyboard plugged into the Pocket dock types directly into the
     * engine -- no keypad mode needed (so e.g. the LSL age quiz, which reads a
     * typed number via kReadNumber, is answerable normally).  Checked before
     * the controller so typed input is never swallowed by keypad/mouse logic. */
    if (!fromDelay) {
        of_keyboard_state_t kb;
        of_input_keyboard_state(&kb);
        /* Presence is a live device-type tag from the dock slot (the firmware
         * clears it within a poll of unplug), so it gates the on-screen
         * keyboard: docked keyboard -> no popup, and a keyboard plugged in or
         * pulled mid-entry retires / restores it. */
        _dockKbPresent = kb.present != 0;
        updateVkbdAutoState();
        if (kb.present) {
            byte flags = 0;
            if (kb.modifiers & (OF_KEYMOD_LCTRL | OF_KEYMOD_RCTRL)) flags |= Common::KBD_CTRL;
            if (kb.modifiers & (OF_KEYMOD_LALT  | OF_KEYMOD_RALT))  flags |= Common::KBD_ALT;
            const bool shift = (kb.modifiers & (OF_KEYMOD_LSHIFT | OF_KEYMOD_RSHIFT)) != 0;
            if (shift)
                flags |= Common::KBD_SHIFT;
            /* Only trust the dock keyboard once it has reported an all-keys-
             * released frame at least once -- a safety net against a stuck or
             * garbage key present from boot (or a held launch key) before we
             * accept input, while still letting a real, idle-at-boot keyboard
             * work normally.  Usages 0x00-0x03 are no-event/error codes, never
             * real keys, so we skip them. */
            bool anyPressed = false;
            for (uint u = 0x04; u < OF_KEYBOARD_MAX_USAGE; ++u) {
                if (of_keyboard_key_pressed(&kb, (uint8_t)u)) {
                    anyPressed = true;
                    if (_dockKbArmed) {
                        Common::KeyCode kc;
                        uint16 ascii;
                        if (hidUsageToScummVM((uint8_t)u, shift, kc, ascii)) {
                            /* A real key typed: the on-screen keyboard is
                             * only in the way (virtual_keyboard=always). */
                            if (_vkbd.visible)
                                hideVirtualKeyboard(true);
                            queueKey(kc, ascii, flags);
                            return;
                        }
                    }
                }
            }
            if (!anyPressed)
                _dockKbArmed = true;
        }
    }

    /* ===== Dock USB mouse =====
     * Relative motion -> cursor, buttons -> left/right click.  Serviced on
     * BOTH passes, unlike the keyboard: the consuming read is safe here
     * because motion is applied to the cursor the moment it is read and
     * button edges are queued the moment they are read -- the same property
     * that makes the controller safe on both passes.  Servicing from
     * delayMillis is what keeps a physical mouse as smooth as the pad cursor
     * while the engine isn't redrawing (static rooms, script waits, loads).
     * Motion is applied BEFORE the buttons so a click's same-poll motion
     * isn't dropped and the click lands at the moved cursor. */
    bool dockMoved = false;
    {
        of_mouse_state_t m;
        of_input_mouse_state(&m);
        if (m.present && (m.dx || m.dy)) {
            /* The OS decodes the dock's packed int8 sample pairs, so dx/dy
             * arrive in true mouse counts.  (The 16-bit fields are NOT 8.8
             * fixed-point: an int16 read of 8.8 data would be bias-free,
             * but the tracer's closed loops drifted ~+5% -- the phantom
             * +256 that an int16 read adds per negative low-byte sample,
             * i.e. the down-right bias.  The fields are {a<<8|b} sample
             * pairs; the "fractions" were just consecutive -2 samples.)
             * Convert at DOCK_PX_PER_COUNT (16.16, px = counts*sens>>16),
             * carrying the remainder so sub-count motion still tracks. */
            /* 0.0833 px/count: HW-calibrated (issue #2).  The original 1.0
             * was ~12x too hot on the 1000+ dpi mice people actually dock;
             * the reporter's sweet spot was 25% of the 0.25 interim base,
             * i.e. 0.0625 px/count, which this base puts at slider 75%.
             * The 25-100 slider therefore spans 0.021-0.083 px/count:
             * plenty of room below the sweet spot for fine work, and the
             * top end is where a low-dpi mouse wants to sit. */
            static const int64 DOCK_PX_PER_COUNT = 5461; /* 0.0833 px/count */
            /* Counts pile up in the firmware accumulator across poll gaps
             * (room loads, script waits) and would land as one giant jump;
             * clamp the applied step and DISCARD the excess -- banking it
             * would replay the backlog as a self-moving cursor. */
            static const int DOCK_MAX_STEP_PX = 64;
            static int32 accX = 0, accY = 0;           /* px<<16 remainders */
            /* dx/dy contract is capability-detected, so one app binary runs
             * on both firmware generations: caps v4 + MOUSE_COUNTS = the OS
             * decoded the dock's packed int8 sample pairs to true counts;
             * older OSes pass the packed fields through raw.  The raw-sum
             * decode (v>>8) + (int8)(v&0xFF) is exact for a single report;
             * for coalesced reports the low-byte overflow carries into the
             * high accumulator, leaving only the historical +1-count-per-
             * negative-b bias (the old slight down-right drift). */
            static int s_dxIsCounts = -1;
            if (s_dxIsCounts < 0) {
                const struct of_capabilities *caps = of_get_caps();
                s_dxIsCounts = (caps && caps->version >= 4 &&
                                (caps->os_features & OF_OS_FEAT_MOUSE_COUNTS)) ? 1 : 0;
            }
            int32 cx = m.dx, cy = m.dy;
            if (!s_dxIsCounts) {
                cx = (m.dx >> 8) + (int8_t)(m.dx & 0xFF);
                cy = (m.dy >> 8) + (int8_t)(m.dy & 0xFF);
            }
            /* Pointer acceleration: velocity -> gain transfer function
             * (libinput-adaptive shape, Windows-style 16.16 piecewise
             * encoding).  Gain < 1 at very low speed gives sub-count
             * precision for verb/inventory clicking, ~1:1 through normal
             * speeds, ramping to a plateau so a flick crosses the room.
             * Velocity is an EMA of counts/ms (per-poll deltas are too
             * quantized to use raw), reset after an idle gap. */
            static const int32 ACC_V0 = 6554,   ACC_G0 = 32768;  /* 0.1 c/ms -> 0.5x */
            static const int32 ACC_V1 = 32768,  ACC_G1 = 65536;  /* 0.5 c/ms -> 1.0x */
            static const int32 ACC_V2 = 196608, ACC_G2 = 196608; /* 3.0 c/ms -> 3.0x */
            static int32 s_accVel = 0;          /* 16.16 counts/ms EMA */
            static uint32 s_accLastMs = 0;
            {
                uint32 now = getMillis();
                uint32 dt = now - s_accLastMs;
                s_accLastMs = now;
                int32 ax = cx < 0 ? -cx : cx, ay = cy < 0 ? -cy : cy;
                int32 mag = (ax > ay) ? ax + (ay >> 1) : ay + (ax >> 1);
                if (dt > 100) {
                    s_accVel = 0;               /* stale: restart the estimate */
                    dt = 8;
                } else if (dt < 1) {
                    dt = 1;
                }
                int32 sp = (int32)(((int64)mag << 16) / (int32)dt);
                if (s_accVel == 0) {
                    /* Cold start / post-idle: seed with the observed speed
                     * instead of ramping from zero -- a fresh stroke used
                     * to spend its first ~8 polls in the low-gain zone
                     * regardless of real speed (a visible hesitation). */
                    s_accVel = sp;
                } else if (sp > s_accVel) {
                    s_accVel += (sp - s_accVel) >> 1;   /* rise fast */
                } else {
                    s_accVel += (sp - s_accVel) >> 2;   /* decay slow */
                }
            }
            int32 gain;
            if (s_accVel <= ACC_V0) {
                gain = ACC_G0;
            } else if (s_accVel <= ACC_V1) {
                gain = ACC_G0 + (int32)((int64)(ACC_G1 - ACC_G0) * (s_accVel - ACC_V0) / (ACC_V1 - ACC_V0));
            } else if (s_accVel <= ACC_V2) {
                gain = ACC_G1 + (int32)((int64)(ACC_G2 - ACC_G1) * (s_accVel - ACC_V1) / (ACC_V2 - ACC_V1));
            } else {
                gain = ACC_G2;
            }
            /* "Mouse Speed" from the Pocket menu.  Preferred source: the
             * dedicated %-slider register (MOUSE_SPEED_PCT, sysreg 0x6C,
             * cores built >= 2026-07-31; reads 0 on older cores).  Legacy
             * fallback: the 3-bit list field parked in the settings
             * register's free bits 22:20 (works on the current core with
             * the mask-patched firmware).  Else 100%. */
            int32 speedMul;
            uint32 pct = *(volatile uint32 *)0x4000006Cu;
            /* The accept window stays 25-400 -- it is what distinguishes
             * "slider register present" from an older core reading 0 --
             * but values above the menu's own max can only be a stale
             * persisted setting from an earlier slider range or a
             * mid-write torn read, so clamp rather than honour them. */
            if (pct >= 25u && pct <= 400u) {
                if (pct > 100u)
                    pct = 100u;
                speedMul = (int32)((pct << 16) / 100u);
            } else {
                static const int32 SPEED_MUL[8] = {
                    65536, 32768, 49152, 98304, 131072, 65536, 65536, 65536 };
                const uint32 platSettings = *(volatile uint32 *)0x40000080u;
                speedMul = SPEED_MUL[(platSettings >> 20) & 7u];
            }
            const int64 scale = ((((int64)DOCK_PX_PER_COUNT * gain) >> 16)
                                 * speedMul) >> 16;
            int64 fx = (int64)cx * scale + accX;
            int64 fy = (int64)cy * scale + accY;
            int mdx = (int)(fx / 65536);
            int mdy = (int)(fy / 65536);
            accX = (int32)(fx - (int64)mdx * 65536);
            accY = (int32)(fy - (int64)mdy * 65536);
            if (mdx >  DOCK_MAX_STEP_PX) mdx =  DOCK_MAX_STEP_PX;
            if (mdx < -DOCK_MAX_STEP_PX) mdx = -DOCK_MAX_STEP_PX;
            if (mdy >  DOCK_MAX_STEP_PX) mdy =  DOCK_MAX_STEP_PX;
            if (mdy < -DOCK_MAX_STEP_PX) mdy = -DOCK_MAX_STEP_PX;
            if (mdx || mdy) {
                _ofGfx->moveMouse(mdx, mdy);
                dockMoved = true;
            }
        }
        /* Button edges are handled even when !present: on hot-unplug the
         * firmware latches release edges for anything still held into this
         * final read, and dropping them would leave the engine with a button
         * stuck down forever. */
        struct { uint16 mask; Common::EventType down, up; } mb[] = {
            { 0x1u, Common::EVENT_LBUTTONDOWN, Common::EVENT_LBUTTONUP },
            { 0x2u, Common::EVENT_RBUTTONDOWN, Common::EVENT_RBUTTONUP },
        };
        for (uint i = 0; i < 2; ++i) {
            const bool down = (m.buttons_pressed  & mb[i].mask) != 0;
            const bool up   = (m.buttons_released & mb[i].mask) != 0;
            if (down && up) {
                /* Both edges in one poll: order by the final level, so a
                 * sub-frame click ends UP and a release+re-press ends DOWN. */
                if (m.buttons & mb[i].mask) {
                    queueMouseEvent(mb[i].up);
                    queueMouseEvent(mb[i].down);
                } else {
                    queueMouseEvent(mb[i].down);
                    queueMouseEvent(mb[i].up);
                }
            } else if (down) {
                queueMouseEvent(mb[i].down);
            } else if (up) {
                queueMouseEvent(mb[i].up);
            }
        }
        /* From delayMillis the engine isn't redrawing -- present the moved
         * cursor ourselves, exactly like the pad path below.  Done here, not
         * there, so mouse motion still presents when SELECT/keypad handling
         * returns before reaching the pad cursor code. */
        if (fromDelay && dockMoved)
            _ofGfx->presentCursor();
    }

    /* Analog stick and D-pad both drive the mouse.  Movement is applied
     * before button handling so clicks land at the current cursor, but
     * button/key events are returned first so continuous movement cannot
     * starve clicks or shortcuts. */
    of_input_state_t state;
    of_input_state(0, &state);

    loadPocketControlConfig();

    if (_ignoreInitialButtons) {
        if (state.buttons != 0) {
            _lastMouseTick = getMillis();
            _mouseAccumX = 0;
            _mouseAccumY = 0;
            _mouseButtonL = false;
            _mouseButtonR = false;
            return;
        }
        _ignoreInitialButtons = false;
    }

    /* NOTE: no copy-protection auto-bypass here.  The SCUMM v5 copy-protection
     * screen (MI2 room 108, Atlantis, ...) reads its answer from the MOUSE
     * CURSOR POSITION, not the keyboard (see engines/scumm/script_v5.cpp
     * o5_stringOps -- "read from a negative index if the mouse cursor is moved
     * to the top").  An earlier version auto-TYPED digits here and returned
     * early every poll, which SWALLOWED mouse movement -> the cursor froze and
     * looked "not visible", making the screen impossible.  So we let normal
     * input through: move the cursor (stick/D-pad), click symbols with A.  The
     * check is disabled (copy_protection=false), so any answer passes -- just
     * enter something and confirm.  (The engine's kFeatureVirtualKeyboard hint
     * for that room is compiled out in room.cpp so the on-screen keyboard does
     * not pop over the wheel; keypad mode / SELECT+X remain available if a
     * screen does want typed input.) */

    /* SELECT is a hold-modifier:
     *   SELECT + D-pad Up/Down    -> master output volume up/down (live).
     *   SELECT + D-pad Left/Right -> music volume down/up (live).
     *     These cover the gap left by the SCUMM v5 in-game menu, which only has
     *     Save/Load/Play/Quit (no volume sliders).
     *   SELECT tapped (released with no volume change) -> toggle the
     *     controller numeric keypad, a keyboard-less way to type codes
     *     (e.g. if the copy-protection auto-bypass above is ever capped out):
     *       Up=1 Down=2 Left=3 Right=4  A=5 B=6 X=7 Y=8  L1=9 R1=0
     *       START=Enter   SELECT=exit
     * While SELECT is held, other input is suspended. */
    if (state.buttons & OF_BTN_SELECT) {
        if ((state.buttons_pressed & OF_BTN_LEFT) &&
            gPocketControls.selectLeft.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectLeft.keycode,
                gPocketControls.selectLeft.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_UP) &&
            gPocketControls.selectUp.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectUp.keycode,
                gPocketControls.selectUp.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_DOWN) &&
            gPocketControls.selectDown.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectDown.keycode,
                gPocketControls.selectDown.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_RIGHT) &&
            gPocketControls.selectRight.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectRight.keycode,
                gPocketControls.selectRight.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_A) &&
            gPocketControls.selectA.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectA.keycode,
                gPocketControls.selectA.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_B) &&
            gPocketControls.selectB.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectB.keycode,
                gPocketControls.selectB.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_X) &&
            gPocketControls.selectX.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectX.keycode,
                gPocketControls.selectX.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_Y) &&
            gPocketControls.selectY.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectY.keycode,
                gPocketControls.selectY.ascii);
            return;
        }

        if ((state.buttons_pressed & OF_BTN_START) &&
            gPocketControls.selectStart.configured) {
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(
                gPocketControls.selectStart.keycode,
                gPocketControls.selectStart.ascii);
            return;
        }

        if (!gPocketControls.selectUp.configured &&
            (state.buttons_pressed & OF_BTN_UP)) {
            _masterVolume = (_masterVolume + 16 > 255) ? 255 : _masterVolume + 16;
            of_mixer_set_master_volume(_masterVolume);
            _selectConsumed = true;
        } else if (!gPocketControls.selectDown.configured &&
            (state.buttons_pressed & OF_BTN_DOWN)) {
            _masterVolume = (_masterVolume - 16 < 0) ? 0 : _masterVolume - 16;
            of_mixer_set_master_volume(_masterVolume);
            _selectConsumed = true;
        } else if (
            ((!gPocketControls.selectLeft.configured &&
            (state.buttons_pressed & OF_BTN_LEFT)) ||
            (!gPocketControls.selectRight.configured &&
            (state.buttons_pressed & OF_BTN_RIGHT)))) {
            int d = (state.buttons_pressed & OF_BTN_RIGHT) ? 16 : -16;
            _musicVolume += d;
            if (_musicVolume < 0)   _musicVolume = 0;
            if (_musicVolume > 255) _musicVolume = 255;
            /* CD music (MI1) flows through ScummVM's kMusicSoundType; MIDI
             * music (MI2) through the of_mixer MUSIC group.  Adjust both so
             * "music volume" works regardless of which a game uses. */
            if (getMixer())
                getMixer()->setVolumeForSoundType(Audio::Mixer::kMusicSoundType, _musicVolume);
            of_mixer_set_group_volume(OF_MIXER_GROUP_MUSIC, _musicVolume);
            _selectConsumed = true;
        } else if (!gPocketControls.selectB.configured &&
            (state.buttons_pressed & OF_BTN_B)) {
            /* SELECT+B = Escape.  SCI menus and many message/dialog windows
             * dismiss/continue on Esc, and we otherwise have no Escape binding
             * (plain Esc is avoided because SCUMM uses it to skip cutscenes).
             * Mark SELECT consumed so the release doesn't toggle the keypad. */
            _selectConsumed = true;
            _selectHeld = true;
            queueKey(Common::KEYCODE_ESCAPE, 27);
            return;
        } else if (!gPocketControls.selectX.configured &&
            (state.buttons_pressed & OF_BTN_X)) {
            /* SELECT+X = toggle the on-screen keyboard by hand: for engines
             * that never raise kFeatureVirtualKeyboard (the AGI parser
             * prompt, DreamWeb) or when the auto popup is off in os.ini. */
            if (_vkbd.visible)
                hideVirtualKeyboard(true);
            else
                showVirtualKeyboard(false);
            _selectConsumed = true;
        } else if (!gPocketControls.selectStart.configured &&
            (state.buttons_pressed & OF_BTN_START)) {
            /* SELECT+START = toggle the numeric keypad, deliberately.  Keypad
             * mode disables the mouse and turns every button into a digit with
             * no on-screen indicator, so a bare SELECT tap must NOT enter it
             * (that looked exactly like a hang -- frozen cursor, buttons typing
             * numbers).  Entering is now an explicit two-button gesture. */
            _keypadMode = !_keypadMode;
            if (_keypadMode && _vkbd.visible)      /* the two overlays are exclusive */
                hideVirtualKeyboard(true);
            _ofGfx->setKeypadMode(_keypadMode);
            _selectConsumed = true;
        }
        _selectHeld = true;
        return;
    }
    if (_selectHeld) {                  /* SELECT just released */
        _selectHeld = false;
        /* A bare SELECT tap only CLOSES the on-screen keyboard or EXITS the
         * keypad (easy escape if either was ever entered); it never enters
         * them.  Entry is SELECT+X / SELECT+START (above). */
        if (!_selectConsumed && _vkbd.visible) {
            hideVirtualKeyboard(true);
        } else if (!_selectConsumed && _keypadMode) {
            _keypadMode = false;
            _ofGfx->setKeypadMode(_keypadMode);
        }
        _selectConsumed = false;
        return;
    }
    if (_vkbd.visible) {
        handleVirtualKeyboardInput(state);
        return;   /* the pad drives the key grid, not the cursor */
    }
    if (_keypadMode) {
        static const struct { uint32 btn; Common::KeyCode kc; uint16 ch; } kp[] = {
            { OF_BTN_UP,    Common::KEYCODE_1, '1' }, { OF_BTN_DOWN,  Common::KEYCODE_2, '2' },
            { OF_BTN_LEFT,  Common::KEYCODE_3, '3' }, { OF_BTN_RIGHT, Common::KEYCODE_4, '4' },
            /* Face buttons are letters a-d: SCI multiple-choice quizzes (the
             * LSL age questions) read a letter keypress, not a digit/click. */
            { OF_BTN_A,     Common::KEYCODE_a, 'a' }, { OF_BTN_B,     Common::KEYCODE_b, 'b' },
            { OF_BTN_X,     Common::KEYCODE_c, 'c' }, { OF_BTN_Y,     Common::KEYCODE_d, 'd' },
            { OF_BTN_L1,    Common::KEYCODE_9, '9' }, { OF_BTN_R1,    Common::KEYCODE_0, '0' },
        };
        for (uint i = 0; i < sizeof(kp) / sizeof(kp[0]); ++i) {
            if (state.buttons_pressed & kp[i].btn) {
                queueKey(kp[i].kc, kp[i].ch);
                return;
            }
        }
        if (state.buttons_pressed & OF_BTN_START) {
            /* Enter, but STAY in keypad mode so a sequence of typed values can
             * be entered (e.g. the LSL age quiz reads a typed number per
             * question via kReadNumber: type digit -> Enter -> read result ->
             * Enter -> next question).  Tap SELECT to leave the keypad when done
             * (that restores the mouse). */
            queueKey(Common::KEYCODE_RETURN, Common::ASCII_RETURN);
            return;
        }
        return;   /* swallow movement/clicks while in keypad mode */
    }
    if ((state.buttons_pressed & OF_BTN_L1) &&
        gPocketControls.l.configured) {
        queueKey(
            gPocketControls.l.keycode,
            gPocketControls.l.ascii);
        return;
    }

    if ((state.buttons_pressed & OF_BTN_R1) &&
        gPocketControls.r.configured) {
        queueKey(
            gPocketControls.r.keycode,
            gPocketControls.r.ascii);
        return;
    }

    uint32 nowMs = getMillis();
    uint32 elapsedMs = (_lastMouseTick == 0) ? 16 : nowMs - _lastMouseTick;
    _lastMouseTick = nowMs;
    if (elapsedMs > 50)
        elapsedMs = 50;

    const int deadzone = 4000;
    const bool slowMouse =
        !gPocketControls.l.configured &&
        (state.buttons & (OF_BTN_L1 | OF_BTN_L2)) != 0;

    const bool fastMouse =
        !gPocketControls.r.configured &&
        (state.buttons & (OF_BTN_R1 | OF_BTN_R2)) != 0;

    int analogMaxRate = slowMouse ? 120 : (fastMouse ? 420 : 260);
    int dpadBaseRate = slowMouse ? 60 : (fastMouse ? 240 : 120);
    /* Cursor rates are in GAME pixels/sec.  A hi-res SCI32 surface (640x480) is
     * twice as wide as the 320-px baseline, so a fixed rate crosses it only half
     * as fast -- the cursor feels sluggish.  Scale the rate up with the surface
     * width so it traverses the screen in the same wall-clock time at any
     * resolution (no change at 320; ~2x at 640).  The L/R slow/fast modifiers
     * above still apply on top. */
    const int surfaceW = _ofGfx ? (int)_ofGfx->getWidth() : 320;
    if (surfaceW > 320) {
        analogMaxRate = analogMaxRate * surfaceW / 320;
        dpadBaseRate  = dpadBaseRate  * surfaceW / 320;
    }
    /* Low-pass the raw axes (one-pole IIR, alpha = 1/4) before the deadzone, so
     * ADC jitter on a held stick averages out to a steady value instead of a
     * trembling one -- a chief cause of the cursor "jumping around".  Residual
     * (<=3 counts after decay) sits well inside the deadzone, so a released
     * stick still reads a hard zero with no drift. */
    _joyFiltX += (state.joy_lx - _joyFiltX) / 4;
    _joyFiltY += (state.joy_ly - _joyFiltY) / 4;
    int lx = _joyFiltX;
    int ly = _joyFiltY;
    if (lx > -deadzone && lx < deadzone) lx = 0;
    if (ly > -deadzone && ly < deadzone) ly = 0;

    int rateX = 0;
    int rateY = 0;
    if (lx != 0)
        rateX += (lx * analogMaxRate) / 32767;
    if (ly != 0)
        rateY += (ly * analogMaxRate) / 32767;

    int dpadX = 0;
    int dpadY = 0;
    if (state.buttons & OF_BTN_LEFT)  --dpadX;
    if (state.buttons & OF_BTN_RIGHT) ++dpadX;
    if (state.buttons & OF_BTN_UP)    --dpadY;
    if (state.buttons & OF_BTN_DOWN)  ++dpadY;
    if (dpadX || dpadY) {
        int dpadRate = (dpadX && dpadY) ? ((dpadBaseRate * 3) / 4) : dpadBaseRate;
        rateX += dpadX * dpadRate;
        rateY += dpadY * dpadRate;
    }

    int dx = pixelsFromRate(rateX, elapsedMs, _mouseAccumX);
    int dy = pixelsFromRate(rateY, elapsedMs, _mouseAccumY);

    bool moved = dx != 0 || dy != 0;
    if (moved)
        _ofGfx->moveMouse(dx, dy);

    /* When servicing from delayMillis() the engine isn't redrawing, so present
     * the cursor ourselves -- this is what decouples cursor smoothness from the
     * game's (low, irregular) frame rate.  presentCursor() no-ops if the cursor
     * is hidden or the splash is still up.  Skipped if the dock mouse already
     * presented this pass (its block above): one flip per pass is enough. */
    if (fromDelay && moved && !dockMoved)
        _ofGfx->presentCursor();

    /* A defaults to left mouse click unless overridden by [controls]. */
    if (gPocketControls.a.configured) {
        if (state.buttons_pressed & OF_BTN_A) {
            queueKey(
                gPocketControls.a.keycode,
                gPocketControls.a.ascii);
            return;
        }
    } else {
        const bool aDown = (state.buttons & OF_BTN_A) != 0;
        if (aDown != _mouseButtonL) {
            _mouseButtonL = aDown;
            queueMouseEvent(
                aDown ? Common::EVENT_LBUTTONDOWN : Common::EVENT_LBUTTONUP);
            return;
        }
    }

    /* B defaults to right mouse click unless overridden by [controls]. */
    if (gPocketControls.b.configured) {
        if (state.buttons_pressed & OF_BTN_B) {
            queueKey(
                gPocketControls.b.keycode,
                gPocketControls.b.ascii);
            return;
        }
    } else {
        const bool bDown = (state.buttons & OF_BTN_B) != 0;
        if (bDown != _mouseButtonR) {
            _mouseButtonR = bDown;
            queueMouseEvent(
                bDown ? Common::EVENT_RBUTTONDOWN : Common::EVENT_RBUTTONUP);
            return;
        }
    }

    /* Controller shortcuts, overridable per game through [controls]. */
    if (state.buttons_pressed & OF_BTN_X) {
        if (gPocketControls.x.configured) {
            queueKey(
                gPocketControls.x.keycode,
                gPocketControls.x.ascii);
        } else {
            queueKey(Common::KEYCODE_RETURN, Common::ASCII_RETURN);
        }
        return;
    }

    if (state.buttons_pressed & OF_BTN_Y) {
        if (gPocketControls.y.configured) {
            queueKey(
                gPocketControls.y.keycode,
                gPocketControls.y.ascii);
        } else {
            queueKey(Common::KEYCODE_SPACE, Common::ASCII_SPACE);
        }
        return;
    }

    if (state.buttons_pressed & OF_BTN_START) {
        if (gPocketControls.start.configured) {
            queueKey(
                gPocketControls.start.keycode,
                gPocketControls.start.ascii);
        } else {
            queueKey(Common::KEYCODE_F5, Common::ASCII_F5);
        }
        return;
    }

    /* Plain Select intentionally has no Escape binding. SCUMM uses Escape
     * as cutscene-abort, so mapping Select there skips to the next scene. */

    if (state.buttons_pressed & OF_BTN_L3) {
        queueKey(Common::KEYCODE_TAB, Common::ASCII_TAB);
        return;
    }

    if (state.buttons_pressed & OF_BTN_R3) {
        queueKey(Common::KEYCODE_PERIOD, '.');
        return;
    }

    /* Pure movement (pad or dock mouse) reaches the engine's hover/verb logic
     * via syncEngineMousePos() in pollEvent(): it queues one catch-up
     * EVENT_MOUSEMOVE whenever the engine's last-seen position is stale.
     * Position-based rather than moved-this-pass so motion applied on
     * delayMillis passes -- where we only move + present -- is never lost,
     * even when this function early-returns above. */
}

/* Queue a catch-up EVENT_MOUSEMOVE if the engine hasn't seen the cursor's
 * current position.  Every queued mouse event stamps the live position (see
 * queueMouseEvent), so this stays one event per actual change, not a flood. */
void OSystem_OpenFPGA::syncEngineMousePos() {
    if (!_ofGfx)
        return;
    if (_ofGfx->getMouseX() != _lastSyncedMouseX || _ofGfx->getMouseY() != _lastSyncedMouseY)
        queueMouseEvent(Common::EVENT_MOUSEMOVE);
}

void OSystem_OpenFPGA::serviceCursorFromWork() {
    if (_inCursorService)               /* re-entered via mixer->FS-load pump */
        return;
    if (g_pumpBusy)                     /* inside an audio pump's FS read -- no
                                         * cursor GPU flip mid-mix; the caller's
                                         * own delayMillis tick services it */
        return;
    uint32 now = of_time_ms();
    if ((uint32)(now - _lastCursorServiceMs) < 16u)   /* ~60 Hz */
        return;
    _lastCursorServiceMs = now;
    _inCursorService = true;
    serviceInput(true);
    _inCursorService = false;
}

void openfpga_service_cursor(void) {
    if (g_ofCursorSystem)
        g_ofCursorSystem->serviceCursorFromWork();
}

void OSystem_OpenFPGA::queueMouseEvent(Common::EventType type) {
    Common::Event ev;
    ev.type = type;
    ev.mouse.x = _ofGfx->getMouseX();
    ev.mouse.y = _ofGfx->getMouseY();
    /* Every mouse event carries the live position, so it also brings the
     * engine up to date -- record that for syncEngineMousePos(). */
    _lastSyncedMouseX = ev.mouse.x;
    _lastSyncedMouseY = ev.mouse.y;
    _eventQueue.push(ev);
}

void OSystem_OpenFPGA::queueKey(Common::KeyCode keycode, uint16 ascii, byte flags) {
    Common::Event ev;
    ev.type = Common::EVENT_KEYDOWN;
    ev.kbdRepeat = false;
    ev.kbd.keycode = keycode;
    ev.kbd.ascii = ascii;
    ev.kbd.flags = flags;
    _eventQueue.push(ev);

    ev.type = Common::EVENT_KEYUP;
    ev.kbdRepeat = false;
    _eventQueue.push(ev);
}

bool OSystem_OpenFPGA::popQueuedEvent(Common::Event &event) {
    if (_eventQueue.empty())
        return false;
    event = _eventQueue.pop();
    return true;
}

bool OSystem_OpenFPGA::hasFeature(Feature f) {
    if (f == kFeatureVirtualKeyboard)
        return true;
    return ModularGraphicsBackend::hasFeature(f);
}

void OSystem_OpenFPGA::setFeatureState(Feature f, bool enable) {
    if (f == kFeatureVirtualKeyboard) {
        /* Engines raise this exactly while a text field is active: SCUMM's
         * original-GUI save-name editor (beginTextInput/endTextInput) and its
         * Y/N prompts, SCI edit controls (kEditControl / SCI32 edit text),
         * the AGI prompt click (port hook in agi/keyboard.cpp), ...  Act on
         * edges only: SCI re-asserts it on every redraw of the field. */
        if (enable == _engineTextInput)
            return;
        _engineTextInput = enable;
        warning("[vkbd] engine text input %s (dock kbd %s, auto %s)",
                enable ? "BEGIN" : "END", _dockKbPresent ? "present" : "absent",
                vkbdAutoAllowed() ? "allowed" : "blocked");
        if (enable) {
            _vkbdDismissed = false;
            if (vkbdAutoAllowed() && !_vkbd.visible)
                showVirtualKeyboard(true);
        } else if (_vkbd.visible && _vkbdAutoShown) {
            hideVirtualKeyboard(false);
        }
        return;
    }
    ModularGraphicsBackend::setFeatureState(f, enable);
}

bool OSystem_OpenFPGA::getFeatureState(Feature f) {
    if (f == kFeatureVirtualKeyboard)
        return _engineTextInput;
    return ModularGraphicsBackend::getFeatureState(f);
}

/* os.ini [scummvm] virtual_keyboard = auto (default) | off | always
 *   auto   -> pop up on engine text input only while no USB keyboard is docked
 *   off    -> never pop up by itself (SELECT+X still opens it)
 *   always -> pop up on engine text input even with a USB keyboard present
 * main.cpp copies the key into ConfMan as openfpga_vkeybd. */
enum { kVkbdModeAuto = 0, kVkbdModeOff = 1, kVkbdModeAlways = 2 };

bool OSystem_OpenFPGA::vkbdAutoAllowed() {
    if (_vkbdMode < 0) {
        _vkbdMode = kVkbdModeAuto;
        if (ConfMan.hasKey("openfpga_vkeybd")) {
            const Common::String m = ConfMan.get("openfpga_vkeybd");
            if (m.equalsIgnoreCase("off") || m.equalsIgnoreCase("false") ||
                m.equalsIgnoreCase("no") || m == "0")
                _vkbdMode = kVkbdModeOff;
            else if (m.equalsIgnoreCase("always"))
                _vkbdMode = kVkbdModeAlways;
        }
    }
    if (_vkbdMode == kVkbdModeOff)
        return false;
    if (_vkbdMode == kVkbdModeAlways)
        return true;
    return !_dockKbPresent;
}

void OSystem_OpenFPGA::showVirtualKeyboard(bool autoShown) {
    if (!_ofGfx || _vkbd.visible)
        return;
    if (_keypadMode) {                     /* the two overlays are exclusive */
        _keypadMode = false;
        _ofGfx->setKeypadMode(false);
    }
    /* A/B become Type/Backspace: release any mouse button the engine still
     * sees held so it is not left stuck down under the keyboard. */
    if (_mouseButtonL) { _mouseButtonL = false; queueMouseEvent(Common::EVENT_LBUTTONUP); }
    if (_mouseButtonR) { _mouseButtonR = false; queueMouseEvent(Common::EVENT_RBUTTONUP); }
    _vkbd.visible = true;
    _vkbd.shift = false;
    _vkbdAutoShown = autoShown;
    _vkbdNavX = _vkbdNavY = 0;
    _ofGfx->setVirtualKeyboard(_vkbd);
    _ofGfx->presentOverlay();
    warning("[vkbd] SHOW (%s)", autoShown ? "auto" : "manual SELECT+X");
}

/* remember=true records a user dismissal (SELECT, or typing on a real
 * keyboard) so the same engine text field does not pop it straight back up;
 * the engine's next false->true edge re-arms.  Engine-driven / hot-plug hides
 * pass false so an unplug mid-entry can bring it back. */
void OSystem_OpenFPGA::hideVirtualKeyboard(bool remember) {
    if (!_vkbd.visible)
        return;
    _vkbd.visible = false;
    _vkbd.shift = false;
    if (remember && _engineTextInput)
        _vkbdDismissed = true;
    _vkbdAutoShown = false;
    warning("[vkbd] HIDE (%s)", remember ? "user/typed" : "engine/hotplug");
    if (_ofGfx) {
        _ofGfx->setVirtualKeyboard(_vkbd);
        _ofGfx->presentOverlay();
    }
}

/* Re-evaluated each time the dock keyboard presence is read: a keyboard
 * plugged in mid-entry retires the on-screen one; one unplugged mid-entry
 * brings it back (unless the user had closed it). */
void OSystem_OpenFPGA::updateVkbdAutoState() {
    if (_vkbd.visible) {
        if (_vkbdAutoShown && !vkbdAutoAllowed())
            hideVirtualKeyboard(false);
    } else if (_engineTextInput && !_vkbdDismissed && vkbdAutoAllowed()) {
        showVirtualKeyboard(true);
    }
}

/* Controller input while the on-screen keyboard is up.  Runs on BOTH service
 * passes (pollEvent and delayMillis), like the keypad: edges are consumed by
 * whichever pass reads them.  Returns having swallowed the pad entirely --
 * the cursor does not move while typing. */
void OSystem_OpenFPGA::handleVirtualKeyboardInput(const of_input_state_t &state) {
    bool changed = false;

    /* Navigation: D-pad, or the left stick past a wide threshold, moves the
     * highlight one key per press with hold-to-repeat (300 ms, then 110 ms).
     * Wraps at the grid edges. */
    int navX = 0, navY = 0;
    if (state.buttons & OF_BTN_LEFT)       navX = -1;
    else if (state.buttons & OF_BTN_RIGHT) navX = 1;
    if (state.buttons & OF_BTN_UP)         navY = -1;
    else if (state.buttons & OF_BTN_DOWN)  navY = 1;
    if (!navX && !navY) {
        const int th = 16000;
        if (state.joy_lx < -th) navX = -1; else if (state.joy_lx > th) navX = 1;
        if (state.joy_ly < -th) navY = -1; else if (state.joy_ly > th) navY = 1;
    }
    const uint32 now = getMillis();
    if (navX || navY) {
        bool step = false;
        if (navX != _vkbdNavX || navY != _vkbdNavY) {
            step = true;
            _vkbdNavDueMs = now + 300;
        } else if ((int32)(now - _vkbdNavDueMs) >= 0) {
            step = true;
            _vkbdNavDueMs = now + 110;
        }
        if (step) {
            _vkbd.col = (uint8)(((int)_vkbd.col + kVkbdCols + navX) % kVkbdCols);
            _vkbd.row = (uint8)(((int)_vkbd.row + kVkbdRows + navY) % kVkbdRows);
            changed = true;
        }
    }
    _vkbdNavX = navX;
    _vkbdNavY = navY;

    if (state.buttons_pressed & OF_BTN_L1) { _vkbd.shift = !_vkbd.shift; changed = true; }
    if (state.buttons_pressed & OF_BTN_R1) { _vkbd.caps  = !_vkbd.caps;  changed = true; }

    if (state.buttons_pressed & OF_BTN_A) {
        const char base = kVkbdKeys[_vkbd.row][_vkbd.col];
        const char ch   = vkbdKeyChar(_vkbd.row, _vkbd.col, _vkbd.shift, _vkbd.caps);
        /* Keycode = the physical (unshifted) key, ascii = the character typed,
         * KBD_SHIFT when they differ -- the contract of the dock keyboard path
         * (hidUsageToScummVM), which every engine here already accepts. */
        const Common::KeyCode kc = (base == ' ') ? Common::KEYCODE_SPACE
                                                 : (Common::KeyCode)(uint8)base;
        const byte flags = (ch != base) ? Common::KBD_SHIFT : 0;
        queueKey(kc, (uint16)(uint8)ch, flags);
        if (_vkbd.shift) { _vkbd.shift = false; changed = true; }   /* one-shot */
    } else if (state.buttons_pressed & OF_BTN_B) {
        queueKey(Common::KEYCODE_BACKSPACE, Common::ASCII_BACKSPACE);
    } else if (state.buttons_pressed & (OF_BTN_X | OF_BTN_START)) {
        queueKey(Common::KEYCODE_RETURN, Common::ASCII_RETURN);
    } else if (state.buttons_pressed & OF_BTN_Y) {
        queueKey(Common::KEYCODE_SPACE, Common::ASCII_SPACE);
    }

    if (changed) {
        _ofGfx->setVirtualKeyboard(_vkbd);
        _ofGfx->presentOverlay();
    }
}

void openfpga_show_splash(void) {
    if (g_splashGfx)
        g_splashGfx->showSplash();
}

Common::MutexInternal *OSystem_OpenFPGA::createMutex() {
    /* Single-threaded port: a real mutex is unnecessary.  Timer-callback
     * re-entrancy (the only concurrency hazard, since the SCI MIDI timer is
     * pumped on the main thread) is handled by the s_inProc guard in
     * openfpga_midi_pump_pending(), not here -- gating the pump on a held
     * mutex starved sound/cue completion and hung SCI games. */
    return new NullMutexInternal();
}

uint32 OSystem_OpenFPGA::getMillis(bool skipRecord) {
    return of_time_ms() - _startTime;
}

/* One guarded audio-servicing tick for delayMillis()'s low-latency loop
 * (g_pumpBusy declared near the top of the file). */
static void pumpAudioTick(OpenFPGAMixerManager *mgr, bool doUpdate) {
    if (g_pumpBusy)
        return;                 /* nested FS-read pump -- the outer tick covers it */
    g_pumpBusy = true;
    extern void openfpga_midi_pump_pending(void);
    extern void openfpga_audiocd_pump(void);
    openfpga_midi_pump_pending();
    openfpga_audiocd_pump();
    if (doUpdate)
        mgr->update();          /* mix + push a block to the HW ring (may read FS) */
    mgr->drain();               /* advance SDK software-mixer voices (cheap) */
    g_pumpBusy = false;
}

void OSystem_OpenFPGA::delayMillis(uint msecs) {
    /* Main-thread audio servicing at 1 ms granularity.  All pumping goes through
     * pumpAudioTick() so a CDDA/speech ISO read can't re-enter the mixer mid-mix
     * (see g_pumpBusy above).  Tried moving this to the 1 kHz timer ISR but
     * of_audio_write from IRQ produces audible vibrato; main-thread is the safer
     * spot even though it can underrun during long engine work. */
    OpenFPGAMixerManager *mgr = (OpenFPGAMixerManager *)_mixerManager;
    /* Commit any staged config INI (no-op unless a flushToDisk staged
     * one and main() has armed commits -- see ConfigWriteStream). */
    openfpga_config_commit_pending();
    pumpAudioTick(mgr, true);
    while (msecs > 0) {
        usleep(1000);
        pumpAudioTick(mgr, (msecs & 0x3) == 0);   /* update (refill) every ~4 ms */
        /* Keep the cursor alive during the wait (~60 Hz internal gate); the flip
         * itself defers to the engine's own frames inside presentCursor(). */
        serviceCursorFromWork();
        --msecs;
    }
    pumpAudioTick(mgr, true);
}

/* Shared by pollEvent, delayMillis, and the graphics manager's
 * updateScreen (DMA blit can stall the main thread).  Pumping here
 * means audio stays gapless even when the engine doesn't return
 * control to its event loop for a frame.  initBackend stashes the
 * concrete manager pointers via openfpga_set_pump_managers so we
 * avoid the virtual-base cast from g_system. */
static DefaultTimerManager   *g_pumpTimerMgr = nullptr;
static OpenFPGAMixerManager  *g_pumpMixerMgr = nullptr;
/* g_pumpBusy is declared above delayMillis() (its per-ms pumps need it). */

void openfpga_set_pump_managers(Common::TimerManager *t, MixerManager *m) {
    g_pumpTimerMgr = (DefaultTimerManager *)t;
    g_pumpMixerMgr = (OpenFPGAMixerManager *)m;
}

void openfpga_drive_audio_and_timers(void) {
    if (!g_pumpTimerMgr || !g_pumpMixerMgr) return;
    if (g_pumpBusy) return;
    g_pumpBusy = true;
    g_pumpTimerMgr->checkTimers();
    openfpga_midi_pump_pending();
    extern void openfpga_audiocd_pump(void);
    openfpga_audiocd_pump();
    g_pumpMixerMgr->update();
    g_pumpMixerMgr->drain();
    g_pumpBusy = false;
}

void openfpga_mixer_pump_only(void) {
    if (!g_pumpMixerMgr || g_pumpBusy) return;
    g_pumpBusy = true;
    /* Light CDDA pump: this runs on latency-critical paths (just before a
     * frame blit in presentFrameInternal, between zip read chunks), where a
     * batched blocking refill would land in the frame time.  It still refills
     * below the emergency floor so audio can't underrun. */
    extern void openfpga_audiocd_pump_light(void);
    openfpga_audiocd_pump_light();
    g_pumpMixerMgr->update();
    g_pumpMixerMgr->drain();
    g_pumpBusy = false;
}

/* Drive audio + MIDI during long, non-yielding RENDER work -- chiefly SCI32
 * 640x480 frames where GfxFrameout composes many/large cels into the frame
 * buffer in one pass, with the data already resident (NO file read) and without
 * returning to delayMillis/pollEvent/updateScreen until the whole frame is
 * drawn.  SCI's own frame throttle is POST-frame (GfxFrameout::throttle runs
 * after frameOut completes), so a single heavy frameOut gets NO audio service
 * for its full duration and the ~120 ms ring cushion underruns -- the LSL7
 * talkie-animation dropout.  Called per screen item from drawScreenItemList so
 * the gap between pumps is one cel draw (a few ms) instead of a whole frame.
 *
 * Unlike openfpga_pump_during_load this deliberately does NOT arm the deep
 * cushion: frameOut runs every frame INCLUDING interactive play, where a deep
 * cushion would push newly-triggered click/SFX seconds back in the FIFO.  It
 * only tops the normal 120 ms ring and advances the MIDI melody so neither
 * stalls mid-frame.  Time-gated to ~6 ms (one mixer block is ~5.3 ms) so a
 * 90-item frame fires at most a handful of real pumps; reentrancy-safe via
 * openfpga_mixer_pump_only's g_pumpBusy guard and the MIDI parser's s_inProc
 * guard (a nested speech/CDDA read pulled by the mixer turns into a no-op). */
extern "C" void openfpga_pump_during_render(void) {
    extern void openfpga_midi_pump_pending(void);
    static uint32 s_lastRenderPumpMs = 0;
    uint32 now = of_time_ms();
    if ((uint32)(now - s_lastRenderPumpMs) < 6u)
        return;
    s_lastRenderPumpMs = now;
    openfpga_midi_pump_pending();
    openfpga_mixer_pump_only();
}

/* Drive audio + MIDI + timers during long, non-yielding engine work -- chiefly
 * SCI1/1.1 room/screen transitions that read+decompress large resource volumes
 * from the streamed ISO without ever returning to delayMillis / pollEvent /
 * updateScreen.  Without this the MIDI parser pump never fires (held notes
 * freeze) and the mixer's ~120 ms HW-ring cushion underruns, so the music stops
 * until the new screen is up.  Called from the FS read path -- the single choke
 * point all load traffic flows through.  Time-gated to ~8 ms (one mixer block is
 * ~5.3 ms) so a burst of block reads can't over-pump.  Reentrancy-safe: funnels
 * into openfpga_drive_audio_and_timers, whose g_pumpBusy guard turns a nested
 * speech/CDDA read (pulled by mgr->update()) into a no-op, and the MIDI parser's
 * s_inProc guard blocks parser re-entry. */
void openfpga_pump_during_load(void) {
    static uint32 s_lastPumpMs = 0;
    uint32 now = of_time_ms();

    /* Arm a DEEP audio cushion for the next ~600 ms, but only when reads are
     * BURSTING (a real load): the engine often follows a burst of reads with
     * >120 ms of pure in-memory work (resource decompress, room kAnimate
     * setup, the transition effect) during which NO read and NO updateScreen
     * fires -- so neither pump site runs and the normal 120 ms ring cushion
     * underruns (the "hiccup between loads").  Pre-filling a deep buffer here
     * rides through that gap.
     *
     * The burst gate matters: arming on EVERY read let a lone resource read
     * every couple of seconds in normal play flap the target 120ms->800ms->
     * drain->repeat; each arm made the mixer rebuild ~700 ms of buffer, and
     * with a rate-converted CDDA stream attached that rebuild is a heavy CPU
     * burst -- the MI1 CD-music picture stutter.  A genuine transition issues
     * dozens of reads within milliseconds, so requiring a few reads in quick
     * succession costs a real load nothing. */
    extern void openfpga_mixer_extend_cushion(uint32 untilMs);
    static uint32 s_burstStartMs = 0;
    static uint32 s_burstReads = 0;
    if ((uint32)(now - s_burstStartMs) > 150u) {
        s_burstStartMs = now;
        s_burstReads = 0;
    }
    ++s_burstReads;
    /* >=4 reads spanning >=50 ms: a real transition sustains both trivially
     * (reads every few ms for hundreds of ms); a lone resource access issues
     * a couple of 32 KB buffer fills inside a millisecond and passes neither.
     * The first 50 ms of a real load run unarmed, which the normal 120 ms
     * cushion covers. */
    if (s_burstReads >= 4u && (uint32)(now - s_burstStartMs) >= 50u)
        openfpga_mixer_extend_cushion(now + 600u);

    /* Keep the cursor moving through long non-yielding loads (SCI room/screen
     * transitions read+decompress large volumes without returning to delayMillis
     * / pollEvent).  serviceCursorFromWork() self-gates to ~60 Hz and, since the
     * engine isn't presenting during a load, presentCursor()'s engine-recent gate
     * passes so the cursor actually redraws.  Its re-entrancy guard swallows the
     * nested load read the mixer pump below may pull. */
    openfpga_service_cursor();

    if ((uint32)(now - s_lastPumpMs) < 8u)
        return;
    s_lastPumpMs = now;
    openfpga_drive_audio_and_timers();
}

void OSystem_OpenFPGA::getTimeAndDate(TimeDate &td, bool skipRecord) const {
    /* The Pocket has no RTC, but SCI's kGetTime(12h/24h) MUST advance: timed
     * Print/Dialog boxes (the "#time" auto-dismiss message/narration windows,
     * e.g. the LSL3 room-130 story recap) count their seconds down by watching
     * the packed h:m:s change once per wall-clock second.  A fixed time froze
     * that countdown, so every such box across ALL SCI games failed to resolve
     * (never dismissed / never shown).  Synthesize an advancing clock from
     * uptime so the seconds tick. */
    uint32 secs = (of_time_ms() - _startTime) / 1000;
    td.tm_sec  = (int)(secs % 60);
    td.tm_min  = (int)((secs / 60) % 60);
    td.tm_hour = (int)((secs / 3600) % 24);
    td.tm_mday = 1;
    td.tm_mon  = 0;
    td.tm_year = 125; /* 2025 - 1900 */
    td.tm_wday = 3;
}

void OSystem_OpenFPGA::quit() {
    for (;;) {}
}

void OSystem_OpenFPGA::logMessage(LogMessageType::Type type, const char *message) {
    /* Show latest message at the bottom two lines (28-29).  Use the
     * VT100 "Erase in Line" escape (\x1b[2K) to clear each row -- vs
     * writing 40 literal spaces, which used to flood phdpd's mirrored
     * byte stream with whitespace even though the on-screen result was
     * the same. */
    char buf[80];
    strncpy(buf, message, 79);
    buf[79] = '\0';
    int len = strlen(buf);
    while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r'))
        buf[--len] = '\0';
    printf("\x1b[28;1H\x1b[2K\x1b[29;1H\x1b[2K\x1b[28;1H%s\r\n", buf);
    fflush(stdout);
}

void OSystem_OpenFPGA::addSysArchivesToSearchSet(Common::SearchSet &s, int priority) {
    /* No system archives on this platform */
}

/* ScummVM's persistent config slot is per-game (monkey1.ini etc.).
 * main() resolves the actual filename via opendir at startup and
 * stashes it here.
 *
 * Persistence model -- DEFERRED COMMIT.  ConfMan.flushToDisk() runs in
 * awkward contexts: notably updateGameGUIOptions() during the engine's
 * createInstance(), i.e. mid-launch while phdpd's UART link still
 * expects the app to keep returning to the launcher pump.  A blocking
 * nonvolatile write there is the same starvation shape as the cdiso
 * CR's sustained ISO scans (launcher UART ACK timeouts) -- the reason
 * createConfigWriteStream() used to return nullptr outright.  Instead
 * of refusing persistence, the stream below never touches the slot
 * from the flush call: it accumulates the INI image in RAM (256 KB
 * hard cap, mirroring the SlotOutStream guard in openfpga_save.cpp)
 * and its destructor only *stages* the finished image.
 * openfpga_config_commit_pending() performs the actual
 * fopen/fwrite/fclose (fclose is the commit -- the OS latches the
 * nonvolatile size on close) and runs from the main-loop pump sites
 * (delayMillis / pollEvent) once main() arms commits right before
 * engine->run() -- the same context where the HW-validated save path
 * already does blocking slot writes -- plus once more after
 * engine->run() returns, so a flush in the game's final moments still
 * lands. */

namespace {

char g_iniPath[256] = "";
const char *iniPath() { return g_iniPath[0] ? g_iniPath : nullptr; }

/* Capacity of the nonvolatile config slot (data.json id 9 "Settings"). */
enum { kConfigDataMax = 0x40000 };  /* 256 KB */

byte  *g_cfgPending      = nullptr;   /* staged, complete INI image */
uint32 g_cfgPendingLen   = 0;
bool   g_cfgPendingValid = false;
bool   g_cfgCommitArmed  = false;     /* set by main() at engine->run() */

class ConfigWriteStream : public Common::MemoryWriteStreamDynamic {
public:
    ConfigWriteStream()
        : Common::MemoryWriteStreamDynamic(DisposeAfterUse::YES),
          _staged(false), _err(false) {}

    ~ConfigWriteStream() override { stage(); }

    uint32 write(const void *dataPtr, uint32 dataSize) override {
        /* Hard 256 KB capacity guard, modeled on SlotOutStream in
         * openfpga_save.cpp: sticky error, and stage() below refuses
         * to replace the previous (good) config with a truncated one,
         * so an aborted oversize write leaves the slot untouched. */
        if (_err || _staged) { _err = true; return 0; }
        uint32 p = (uint32)pos();
        if (p >= (uint32)kConfigDataMax ||
            dataSize > (uint32)kConfigDataMax - p) {
            warning("[config] INI exceeds the %u-byte slot -- config write aborted",
                    (uint32)kConfigDataMax);
            _err = true;
            return 0;
        }
        return Common::MemoryWriteStreamDynamic::write(dataPtr, dataSize);
    }

    bool flush() override { stage(); return !_err; }
    bool err() const override { return _err; }

private:
    void stage() {
        if (_staged) return;
        _staged = true;
        if (_err) {
            warning("[config] not staged (write error/overflow); "
                    "previous config preserved");
            return;
        }
        uint32 n = (uint32)size();
        byte *copy = nullptr;
        if (n) {
            copy = (byte *)malloc(n);
            if (!copy) {
                warning("[config] OOM staging %u bytes; config not persisted", n);
                return;
            }
            memcpy(copy, getData(), n);
        }
        free(g_cfgPending);            /* coalesce: newest flush wins */
        g_cfgPending      = copy;
        g_cfgPendingLen   = n;
        g_cfgPendingValid = true;
    }

    bool _staged;
    bool _err;
};

} // namespace

void openfpga_config_commit_arm(void) {
    g_cfgCommitArmed = true;
}

void openfpga_config_commit_pending(void) {
    if (!g_cfgCommitArmed || !g_cfgPendingValid)
        return;
    if (g_pumpBusy)
        return;                        /* never block inside an audio pump */
    static bool inCommit = false;
    if (inCommit)
        return;
    inCommit = true;

    /* Take ownership of the staged image up front so a flush triggered
     * while we're writing restages cleanly instead of aliasing. */
    byte  *data = g_cfgPending;
    uint32 len  = g_cfgPendingLen;
    g_cfgPending      = nullptr;
    g_cfgPendingLen   = 0;
    g_cfgPendingValid = false;

    const char *path = iniPath();
    if (path) {
        FILE *f = fopen(path, "wb");
        if (!f) {
            warning("[config] fopen('%s') failed; config not persisted", path);
        } else {
            bool ok = (len == 0) || (fwrite(data, 1, len, f) == len);
            /* fclose() is the commit: the OS latches the nonvolatile
             * slot size on close. */
            if (fclose(f) != 0)
                ok = false;
            if (!ok)
                warning("[config] short write persisting '%s' (%u bytes)",
                        path, len);
        }
    }
    free(data);
    inCommit = false;
}

void openfpga_set_config_path(const char *path) {
    if (!path) { g_iniPath[0] = '\0'; return; }
    snprintf(g_iniPath, sizeof(g_iniPath), "%s", path);
    of_file_slot_register(9, g_iniPath);
}


Common::SeekableReadStream *OSystem_OpenFPGA::createConfigReadStream() {
    const char *path = iniPath();
    if (!path) return nullptr;
    FILE *f = fopen(path, "rb");
    if (!f) return nullptr;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return nullptr; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return nullptr; }
    fseek(f, 0, SEEK_SET);
    byte *buf = (byte *)malloc((size_t)sz);
    if (!buf) { fclose(f); return nullptr; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return nullptr; }
    fclose(f);
    return new Common::MemoryReadStream(buf, (uint32)sz, DisposeAfterUse::YES);
}

Common::WriteStream *OSystem_OpenFPGA::createConfigWriteStream() {
    /* Deferred-commit stream (see the block comment above
     * ConfigWriteStream): flushToDisk() only stages the INI image in
     * RAM here -- the blocking slot write happens later, at the next
     * delayMillis()/pollEvent() pump after main() arms commits, safely
     * out of the launcher's UART-critical startup phase (whose pump a
     * synchronous write here used to starve). */
    if (!iniPath())
        return nullptr;
    return new ConfigWriteStream();
}

Common::Path OSystem_OpenFPGA::getDefaultConfigFileName() {
    const char *path = iniPath();
    return path ? Common::Path(path) : Common::Path();
}

Common::Path OSystem_OpenFPGA::getDefaultLogFileName() {
    return Common::Path();
}

void OSystem_OpenFPGA::messageBox(LogMessageType::Type type, const char *message) {
    /* Don't show GUI dialog — just log and continue.  Use \x1b[2K to
     * clear each row instead of padding spaces. */
    char buf[41];
    strncpy(buf, message, 40);
    buf[40] = '\0';
    printf("\x1b[25;1H\x1b[2KMSGBOX:\x1b[26;1H\x1b[2K%s", buf);
    fflush(stdout);
}

void OSystem_OpenFPGA::fatalError() {
    /* Show the terminal so the user can read the panic message even
     * if the engine had switched to framebuffer-only display. */
    of_video_set_display_mode(OF_DISPLAY_TERMINAL);
    printf("\x1b[27;1H\x1b[2K*** FATAL ERROR — halted ***");
    fflush(stdout);
    for (;;) { usleep(100 * 1000); }
}
