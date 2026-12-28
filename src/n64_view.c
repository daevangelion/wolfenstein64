#include "wl_def.h"
#include "n64_view.h"
#include <malloc.h>

#if defined(USE_SHADING) || defined(USE_DIR3DSPR) || defined(USE_SKYWALLPARALLAX) || \
    defined(USE_FLOORCEILINGTEX) || defined(USE_PARALLAX) || defined(USE_CLOUDSKY) || \
    defined(USE_STARSKY) || defined(USE_RAIN) || defined(USE_SNOW)
#error RDPVIEW does not implement the optional software view effects; use RDPVIEW=0
#endif

// Render into the CI8 screen by writing intensity i as index i. Wall
// textures use I8; sprites use a CI8 texture with an IA16 TLUT providing
// the same intensity, plus one transparent index unused by the sprites.
static bool viewattached, spritemode;

#define SPRITE_BYTES (TEXTURESIZE * TEXTURESIZE)
#define HALF_BYTES   (SPRITE_BYTES / 2)  // Half of TMEM holds the TLUT.
#define SPRITE_SLOTS 96

typedef struct
{
    int shapenum;  // -1 until populated
    uint32_t frame;
    uint8_t top, bottom;  // inclusive occupied rows
} spriteslot_t;

static byte *spritepages;
static spriteslot_t spriteslots[SPRITE_SLOTS];
static int16_t *spriteslotof;
static uint32_t viewframe;
static int loadedslot, loadedhalf;
static uint16_t spritetlut[256] __attribute__((aligned(16)));
static byte spritekey;

// Shared traversal of the compiled column posts, as in the CPU scaler.
#define FOR_SHAPE_PIXELS(shape, column, row, colour, body)                            \
    for (int column = (shape)->leftpix; column <= (shape)->rightpix; ++column)         \
    {                                                                              \
        byte *pixels = (byte *)(shape);                                            \
        byte *cmds = pixels + (shape)->dataofs[column - (shape)->leftpix];            \
        for (int end = READWORD(cmds) >> 1; end; cmds += 6, end = READWORD(cmds) >> 1)  \
        {                                                                          \
            int16_t base = READWORD(cmds + 2);                                      \
            for (int row = READWORD(cmds + 4) >> 1; row < end; ++row)                 \
            {                                                                      \
                byte colour = pixels[base + row];                                  \
                body                                                               \
            }                                                                      \
        }                                                                          \
    }

void N64_ViewInit(void)
{
    const int count = PMSoundStart - PMSpriteStart;
    bool used[256] = { false };
    for (int i = 0; i < count; ++i)
    {
        if (!pageLengths[PMSpriteStart + i])
            continue;
        const compshape_t *shape = (const compshape_t *)PM_GetSpritePage(i);
        FOR_SHAPE_PIXELS(shape, column, row, colour, used[colour] = true;)
    }

    int key = 0;
    while (key < 256 && used[key])
        ++key;
    if (key == 256)
        Quit("N64_ViewInit: no unused palette index for sprite transparency");
    spritekey = key;
    for (int i = 0; i < 256; ++i)
        spritetlut[i] = i == key ? 0 : (i << 8) | 0xff;
    data_cache_hit_writeback(spritetlut, sizeof spritetlut);

    spritepages = memalign(16, SPRITE_SLOTS * SPRITE_BYTES);
    if (!spritepages)
        Quit("N64_ViewInit: out of memory for sprite pages");
    spriteslotof = SafeMalloc(count * sizeof *spriteslotof);
    for (int i = 0; i < count; ++i)
        spriteslotof[i] = -1;
    for (int i = 0; i < SPRITE_SLOTS; ++i)
        spriteslots[i].shapenum = -1;
}

bool N64_ViewActive(void)
{
    return viewattached;
}

void N64_ViewDetach(void)
{
    if (viewattached)
    {
        rdpq_detach();
        viewattached = false;
    }
}

void N64_ViewFinish(void)
{
    if (viewattached)
    {
        N64_ViewDetach();
        rspq_wait();
    }
}

void N64_ViewFill(uint8_t ceiling, uint8_t floor)
{
    // Fill mode uses a 32-bit pattern. Alias four indices to one RGBA pixel.
    assert(viewscreenx % 4 == 0 && viewwidth % 4 == 0);
    const surface_t words = surface_make(screenBuffer->buffer, FMT_RGBA32,
        screenBuffer->width / 4, screenBuffer->height, screenBuffer->stride);
    const int x0 = viewscreenx / 4, x1 = (viewscreenx + viewwidth) / 4;
    const int ymid = viewscreeny + viewheight / 2;
    rdpq_attach(screenBuffer, NULL);
    viewattached = true;
    spritemode = false;
    ++viewframe;

    rdpq_set_color_image(&words);
    rdpq_set_mode_fill(RGBA32(ceiling, ceiling, ceiling, ceiling));
    rdpq_fill_rectangle(x0, viewscreeny, x1, ymid);
    rdpq_set_fill_color(RGBA32(floor, floor, floor, floor));
    rdpq_fill_rectangle(x0, ymid, x1, viewscreeny + viewheight);

    rdpq_set_color_image(screenBuffer);
    rdpq_set_scissor(viewscreenx, viewscreeny, viewscreenx + viewwidth, viewscreeny + viewheight);
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_TEX);
    rdpq_mode_persp(true);
    rdpq_mode_filter(FILTER_POINT);
    rdpq_mode_dithering(DITHER_NONE_NONE);
}

static void SpriteMode(void)
{
    if (spritemode)
        return;
    rdpq_set_mode_standard();
    rdpq_mode_combiner(RDPQ_COMBINER_TEX);
    rdpq_mode_filter(FILTER_POINT);
    rdpq_mode_dithering(DITHER_NONE_NONE);
    rdpq_mode_tlut(TLUT_IA16);
    rdpq_mode_alphacompare(128);
    rdpq_tex_upload_tlut(spritetlut, 0, 256);  // The walls used all of TMEM.
    loadedslot = -1;
    spritemode = true;
}

static int SpriteSlot(int shapenum, const compshape_t *shape)
{
    int slot = spriteslotof[shapenum];
    if (slot >= 0)
    {
        spriteslots[slot].frame = viewframe;
        return slot;
    }

    slot = 0;
    for (int i = 1; i < SPRITE_SLOTS; ++i)
        if (viewframe - spriteslots[i].frame > viewframe - spriteslots[slot].frame)
            slot = i;
    // All prior frames finished before N64_ViewFill. If every slot was
    // used in this frame, drain queued texture reads before replacing one.
    if (spriteslots[slot].frame == viewframe)
        rspq_wait();
    if (spriteslots[slot].shapenum >= 0)
        spriteslotof[spriteslots[slot].shapenum] = -1;
    if (loadedslot == slot)
        loadedslot = -1;

    byte *page = spritepages + slot * SPRITE_BYTES;
    int top = TEXTURESIZE, bottom = 0;
    memset(page, spritekey, SPRITE_BYTES);
    FOR_SHAPE_PIXELS(shape, column, row, colour,
    {
        page[column * TEXTURESIZE + row] = colour;
        if (row < top)
            top = row;
        if (row > bottom)
            bottom = row;
    })
    data_cache_hit_writeback(page, SPRITE_BYTES);
    spriteslots[slot] = (spriteslot_t) { shapenum, viewframe, top, bottom };
    spriteslotof[shapenum] = slot;
    return slot;
}

static void SpriteSpan(int slot, int half, int x0, int x1, int y0, int y1,
                       int actx, int toppix, float step)
{
    if (loadedslot != slot || loadedhalf != half)
    {
        const surface_t tex = surface_make_linear(spritepages + slot * SPRITE_BYTES + half * HALF_BYTES,
            FMT_CI8, TEXTURESIZE, TEXTURESIZE / 2);
        rdpq_tex_upload(TILE0, &tex, NULL);
        loadedslot = slot;
        loadedhalf = half;
    }

    // CPU spans start at floor(texel / step); sample just below the far
    // edge of each destination pixel to invert that mapping.
    const float t = (x0 - actx + 1) * step - (TEXTURESIZE / 2) * half - 1.f / 32;
    const float s = (y0 - toppix + 1) * step - 1.f / 32;
    const float delta = MIN(step, 32767.f / 1024); // signed 5.10 derivative
    rdpq_texture_rectangle_flip_raw(TILE0, viewscreenx + x0, viewscreeny + y0,
        viewscreenx + x1, viewscreeny + y1, s, t, delta, delta);
}

void N64_ViewSprite(int shapenum, int actx, int toppix, int scale, int height)
{
    if (!pageLengths[PMSpriteStart + shapenum])
        return;
    const compshape_t *shape = (const compshape_t *)PM_GetSpritePage(shapenum);
    const fixed fracstep = FixedDiv(scale, TEXTURESIZE / 2);
    const int x0 = MAX(0, actx + ((shape->leftpix * fracstep) >> FRACBITS));
    const int x1 = MIN(viewwidth, actx + (((shape->rightpix + 1) * fracstep) >> FRACBITS));
    if (x0 >= x1)
        return;

    SpriteMode();
    const int slot = SpriteSlot(shapenum, shape);
    const int y0 = MAX(0, toppix + ((spriteslots[slot].top * fracstep) >> FRACBITS));
    const int y1 = MIN(viewheight, toppix + (((spriteslots[slot].bottom + 1) * fracstep) >> FRACBITS));
    if (y0 >= y1)
        return;

    const int split = actx + (((TEXTURESIZE / 2) * fracstep) >> FRACBITS);
    const float step = (float)(1 << FRACBITS) / fracstep;
    for (int x = x0; x < x1; )
    {
        if (height && wallheight[x] >= height)
        {
            ++x;
            continue;
        }
        int end = x + 1;
        while (end < x1 && (!height || wallheight[end] < height))
            ++end;

        if (x < split)
            SpriteSpan(slot, 0, x, MIN(end, split), y0, y1, actx, toppix, step);
        if (end > split)
            SpriteSpan(slot, 1, MAX(x, split), end, y0, y1, actx, toppix, step);
        x = end;
    }
}
