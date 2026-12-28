#include "n64_main.h"
#include "id_us.h"
#include "wl_def.h"
#include "n64_view.h"
#include <usb.h>
#include <malloc.h>

#define SRAM_START_ADDR  0x08000000
#define SRAM_SIZE 0x20000
#define PI_BSD_DOM2_LAT ((volatile uint32_t*) 0xA4600024)
#define PI_BSD_DOM2_PWD ((volatile uint32_t*) 0xA4600028)
#define PI_BSD_DOM2_PGS ((volatile uint32_t*) 0xA460002C)
#define PI_BSD_DOM2_RLS ((volatile uint32_t*) 0xA4600030)
#define SAVE_ADDR (SRAM_START_ADDR+sizeof(N64Config))
#define SAVE_END_ADDR (SRAM_START_ADDR+SRAM_SIZE)

void N64_Init(void)
{
    debug_init_isviewer();
    debug_init_usblog();
    dfs_init(DFS_DEFAULT_LOCATION);

    rdpq_init();

#if DEBUG_RDP
    rdpq_debug_start();
    rdpq_debug_log(true);
#endif

    joypad_init();
    usb_initialize();

    // set up SRAM DMA parameters
    disable_interrupts();
    *PI_BSD_DOM2_LAT = 0x5;
    *PI_BSD_DOM2_PWD = 0xc;
    *PI_BSD_DOM2_PGS = 0xd;
    *PI_BSD_DOM2_RLS = 0x2;
    enable_interrupts();
#ifdef SHOWFPS
    rdpq_text_register_font(FONT_BUILTIN_DEBUG_MONO, rdpq_font_load_builtin(FONT_BUILTIN_DEBUG_MONO));
#endif
}

typedef struct  __attribute__((aligned(16))) {
    word    magic;
    uint8_t sd;
    uint8_t sm;
    uint8_t DigiMode;
    uint8_t MoveMode;
    uint8_t viewsize;
    uint8_t stickadjustment;
    uint8_t mouseadjustment;
    uint8_t autorun;
    int8_t  buttonjoy[16];
    int8_t  buttonmouse[2];
    HighScore scores[MaxScores];
} N64Config;

void N64_LoadConfig(void)
{
    N64Config config __attribute__((aligned(16)));

    data_cache_hit_invalidate(&config, sizeof config);
    dma_read_raw_async(&config, SRAM_START_ADDR, sizeof config);
    dma_wait();

    if (config.magic == 0xfefa)
    {
        memcpy(Scores, config.scores, sizeof config.scores);
        memcpy(buttonjoy, config.buttonjoy, sizeof config.buttonjoy);
        memcpy(buttonmouse, config.buttonmouse, sizeof config.buttonmouse);

        viewsize = config.viewsize;
        mouseadjustment = config.mouseadjustment;
        stickadjustment = config.stickadjustment;
        MoveMode = !!config.MoveMode;
        autorun = !!config.autorun;

        if(mouseadjustment<0) mouseadjustment=0;
        else if(mouseadjustment>9) mouseadjustment=9;

        if(viewsize<4) viewsize=4;
        else if(viewsize>21) viewsize=21;

        if(stickadjustment<0) stickadjustment=0;
        else if(stickadjustment>120) stickadjustment=120;

        MainMenu[6].active=1;
        MainItems.curpos=0;
    }
    else
    {
        config.sm = smm_AdLib;
        config.sd = sdm_AdLib;
        config.DigiMode = sds_SoundBlaster;
        viewsize = 20;                          // start with a good size
        mouseadjustment=5;
        stickadjustment=56;
        MoveMode = 0;
        autorun = false;
        N64_SaveConfig();
    }

    SD_SetMusicMode (config.sm);
    SD_SetSoundMode (config.sd);
    SD_SetDigiDevice (config.DigiMode);
}

void N64_SaveConfig(void)
{
    N64Config config __attribute__((aligned(16)));

    config.magic = 0xfefa;
    config.sd = SoundMode;
    config.sm = MusicMode;
    config.DigiMode = DigiMode;
    config.MoveMode = MoveMode;
    config.autorun = autorun;
    memcpy(config.scores, Scores, sizeof config.scores);
    memcpy(config.buttonjoy, buttonjoy, sizeof config.buttonjoy);
    memcpy(config.buttonmouse, buttonmouse, sizeof config.buttonmouse);
    config.viewsize = viewsize;
    config.mouseadjustment = mouseadjustment;
    config.stickadjustment = stickadjustment;

    data_cache_hit_writeback(&config, sizeof config);
    dma_write_raw_async(&config, SRAM_START_ADDR, sizeof config);
    dma_wait();
}

// Estimate frame work at 60 Hz, excluding display waits and CalcTics idle
// time. Audio synthesis follows elapsed time, so normalize its cost too.
#define PACE_REFRESH     (TICKS_PER_SECOND / 60)
#define PACE_SLOW        (PACE_REFRESH * 95 / 100)
#define PACE_FAST        (PACE_REFRESH * 85 / 100)
#define PACE_FAST_FRAMES 60
#define PACE_GAP         (TICKS_PER_SECOND / 10)

static uint32_t pace_lastentry, pace_lastexit, pace_audio, pace_idle, pace_average;
static uint32_t pace_idlestart, pace_idleaudio;
#ifdef HIRES
static uint32_t pace_idle_submit;
#endif
static int pace_fastframes;
static bool pace_halfrate;

void N64_CountAudio(uint32_t ticks)
{
    pace_audio += ticks;
}

void N64_BeginIdle(void)
{
    pace_idlestart = TICKS_READ();
    pace_idleaudio = pace_audio;
#ifdef HIRES
    pace_idle_submit = 0;
#endif
}

void N64_EndIdle(void)
{
    uint32_t elapsed = TICKS_READ() - pace_idlestart;
#ifdef HIRES
    elapsed -= MIN(elapsed, pace_idle_submit);
#endif
    pace_idle += elapsed;
    pace_audio = pace_idleaudio;
}

static void PaceFrame(void)
{
    uint32_t now = TICKS_READ();
    uint32_t period = now - pace_lastentry;
    uint32_t busy = now - pace_lastexit;
    uint32_t work = busy - MIN(pace_idle, busy);
    uint32_t audio = MIN(pace_audio, work);
    pace_lastentry = now;
    pace_audio = 0;
    pace_idle = 0;

    // Ignore loading/menu gaps and calls within the same timer tick.
    if (!period || period > PACE_GAP)
    {
        pace_fastframes = 0;
        return;
    }

    uint32_t work60 = work - audio +
        (uint32_t)((uint64_t)audio * PACE_REFRESH / period);
    pace_average += ((int32_t)work60 - (int32_t)pace_average) / 8;

    bool halfrate = pace_halfrate;
    if (pace_average > PACE_SLOW)
    {
        halfrate = true;
        pace_fastframes = 0;
    }
    else if (halfrate)
    {
        pace_fastframes = pace_average < PACE_FAST ? pace_fastframes + 1 : 0;
        if (pace_fastframes >= PACE_FAST_FRAMES)
            halfrate = false;
    }

    if (halfrate != pace_halfrate)
    {
        pace_halfrate = halfrate;
        display_set_fps_limit(halfrate ? 30 : 0);
    }
}

// The RDP reads the CI8 screen and palette asynchronously. CPU writers must
// wait before reusing either; unrelated CPU work can overlap the blit.
static volatile bool presentbusy;

static void PresentDone(void *framebuffer)
{
    display_show(framebuffer);
    presentbusy = false;
}

static void WaitBlit(void)
{
    while (presentbusy)
        ;
}

static void BlitToDisplay(surface_t *cur, surface_t *source, uint16_t *palette)
{
    rdpq_attach_clear(cur, NULL);
    rdpq_set_mode_copy(false);
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_tex_upload_tlut(palette, 0, 256);
    rdpq_tex_blit(source, 0, 0, NULL);
#ifdef SHOWFPS
    rdpq_text_printf(NULL, FONT_BUILTIN_DEBUG_MONO, 16, 20, "FPS: %f", display_get_fps());
#endif
}

#ifdef HIRES
// Keep at most one view waiting for a front buffer and one blit in flight.
// Each job owns a palette snapshot until the display callback completes.
static surface_t *pending_source, *blit_source;
static uint16_t blit_palettes[2][256] __attribute__((aligned(16)));
static unsigned pending_palette, next_palette;
static bool defer_view, last_was_view;

static void SubmitPending(bool wait)
{
    if (!pending_source)
        return;
    if (wait)
        WaitBlit();
    else if (presentbusy || N64_ViewActive())
        return;

    surface_t *cur = display_try_get();
    if (!cur)
    {
        if (!wait)
            return;
        cur = display_get();
    }

    const uint32_t start = !wait ? TICKS_READ() : 0;
    BlitToDisplay(cur, pending_source, UncachedUShortAddr(blit_palettes[pending_palette]));
    blit_source = pending_source;
    pending_source = NULL;
    presentbusy = true;
    rdpq_detach_cb(PresentDone, cur);
    if (!wait)
        pace_idle_submit += TICKS_READ() - start;
}

void N64_ServicePresent(void)
{
    SubmitPending(false);
}

void N64_WaitScreen(surface_t *surface)
{
    if (surface == screenBuffer)
        N64_ViewFinish();
    VL_WaitBackCopy(surface);
    if (pending_source == surface)
        SubmitPending(true);
    if (blit_source == surface)
        WaitBlit();
    N64_ServicePresent();
}

void N64_WaitPresent(void)
{
    N64_ViewFinish();
    VL_WaitBackCopy(screenBuffer);
    SubmitPending(true);
    WaitBlit();
}

bool N64_BeginBackFrame(bool allow_defer)
{
    defer_view = allow_defer;
    return allow_defer && last_was_view;
}

void N64_EndBackFrame(void)
{
    defer_view = false;
}

static void QueuePresent(surface_t *surface, bool defer)
{
    PaceFrame();
    N64_ViewDetach();
    SubmitPending(true);  // The older view goes first even if this one is ready.

    pending_source = surface;
    pending_palette = next_palette;
    next_palette ^= 1;
    memcpy(UncachedUShortAddr(blit_palettes[pending_palette]), UncachedUShortAddr(curpal), sizeof curpal);
    SubmitPending(!defer);
    pace_lastexit = TICKS_READ();
}

void Present(surface_t *surface)
{
    if (surface == screenBuffer)
        VL_CompleteBackView();
    last_was_view = defer_view = false;
    QueuePresent(surface, false);
}

void N64_PresentView(surface_t *surface)
{
    if (!defer_view)
    {
        Present(surface);
        return;
    }
    last_was_view = true;
    QueuePresent(surface, true);
}

#else

void N64_WaitPresent(void)
{
    WaitBlit();
#ifdef RDPVIEW
    N64_ViewFinish();
#endif
}

void Present(surface_t *surface)
{
    PaceFrame();
    WaitBlit();
#ifdef RDPVIEW
    // Keep the view and blit in queue order. The same callback fences both.
    N64_ViewDetach();
#endif
    surface_t *cur = display_get();
    BlitToDisplay(cur, surface, UncachedUShortAddr(curpal));
    presentbusy = true;
    rdpq_detach_cb(PresentDone, cur);
    pace_lastexit = TICKS_READ();
}
#endif

#define BUFSIZE 4096

typedef struct {
    unsigned long pi;
} ReadBuf;

int close_read_sram(void *cookie)
{
    free(cookie);
    return 0;
}

int read_sram(void *cookie, char *buf, int len)
{
    ReadBuf *b = cookie;

    if (b->pi + len < b->pi)
        return 0;
    if (b->pi + len >= SAVE_END_ADDR)
        return 0;

    data_cache_hit_writeback_invalidate((void*)(((uintptr_t)buf)&~15), (len + 15)&-15);
    dma_read_async(buf, b->pi, len);
    dma_wait();
    b->pi += len;
    return len;
}

FILE *N64_ReadSave(void)
{
    ReadBuf *buf = malloc(sizeof(ReadBuf));
    assertf(buf, "out of memory");
    buf->pi = SAVE_ADDR;
    return funopen(buf, read_sram, NULL, NULL, close_read_sram);
}

#define BUFSIZE 4096

typedef struct  __attribute__((aligned(16))){
    byte data[BUFSIZE];
    int offset;
    unsigned long pi;
} WriteBuf;

int write_sram(void *cookie, const char *buf, int len)
{
    int count;
    int written = 0;
    WriteBuf *b = cookie;
    while (len > 0)
    {
        if (b->pi >= SAVE_END_ADDR)
            return written;

        count = MIN(len, BUFSIZE - b->offset);
        memcpy(UncachedAddr(&b->data[b->offset]), &buf[written], count);
        b->offset += count;
        written += count;
        len -= count;
        if (b->offset == BUFSIZE)
        {
            dma_write_raw_async(UncachedAddr(b->data), b->pi, BUFSIZE);
            b->offset = 0;
            b->pi += BUFSIZE;
            dma_wait();
        }
    }
    return written;
}

int close_write_sram(void *cookie)
{
    WriteBuf *b = cookie;
    if (b->offset > 0)
    {
        dma_write_raw_async(UncachedAddr(b->data), b->pi, (b->offset+1)&~1);
        dma_wait();
    }
    free(cookie);
    return 0;
}

FILE *N64_WriteSave(void)
{
    WriteBuf *buf = memalign(16, sizeof(WriteBuf));
    assertf(buf, "out of memory");
    buf->offset = 0;
    buf->pi = SAVE_ADDR;
    return funopen(buf, NULL, write_sram, NULL, close_write_sram);
}
