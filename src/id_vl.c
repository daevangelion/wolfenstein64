// ID_VL.C

#include <string.h>
#include "wl_def.h"
#include "n64_main.h"

// Uncomment the following line, if you get destination out of bounds
// assertion errors and want to ignore them during debugging
//#define IGNORE_BAD_DEST

#ifdef IGNORE_BAD_DEST
#undef assert
#define assert(x) if(!(x)) return
#define assert_ret(x) if(!(x)) return 0
#else
#define assert_ret(x) assert(x)
#endif

boolean fullscreen = true;
boolean usedoublebuffering = true;
unsigned screenWidth = 320 * UI_SCALE;
unsigned screenHeight = 200 * UI_SCALE;
int      screenBits = 16;

unsigned screenPitch;

surface_t *screenBuffer = NULL;
surface_t storedScreen, screenGrab;
unsigned bufferPitch;

boolean	 screenfaded;
unsigned bordercolor;

uint32_t *ylookup;

uint16_t palette1[256], palette2[256];
uint16_t curpal[256] __attribute__((aligned(16)));


#define CASSERT(x) extern int ASSERT_COMPILE[((x) != 0) * 2 - 1];
#define RGB(r, g, b) ((r>>1<<11)|(g>>1<<6)|(b>>1<<1)|1)

uint16_t gamepal[]={
#ifdef SPEAR
    #include "sodpal.inc"
#else
    #include "wolfpal.inc"
#endif
};

CASSERT(lengthof(gamepal) == 256)

//===========================================================================

void VL_Wait(uint32_t ms)
{
    // Poll audio while waiting so that sound plays during fade outs during the intro.
    uint64_t start = get_ticks_ms();
    while (get_ticks_ms() - start < (uint64_t) ms)
    {
#ifdef HIRES
        N64_ServicePresent();
#endif
        SD_Poll();
    }
}

void VL_WaitVBL(uint32_t a)
{
    VL_Wait(a*8);
}

/*
=======================
=
= VL_Shutdown
=
=======================
*/

void VL_Shutdown (void)
{
    N64_WaitPresent();
    rspq_wait();
    surface_free(&storedScreen);
    surface_free(&screenGrab);
    display_close();

    free (ylookup);
    free (pixelangle);
    free (wallheight);
#if defined(USE_FLOORCEILINGTEX) || defined(USE_CLOUDSKY)
    free (spanstart);

    spanstart = NULL;
#endif
    screenBuffer = NULL;
    ylookup = NULL;
    pixelangle = NULL;
    wallheight = NULL;
}

void VL_ClearScreen(uint8_t c)
{
#ifdef HIRES
  VL_BackViewDrawn();
  N64_WaitScreen(screenBuffer);
#else
  N64_WaitPresent();
#endif
  memset(screenBuffer->buffer, c, screenBuffer->height * screenBuffer->stride);
}


/*
=======================
=
= VL_SetVGAPlaneMode
=
=======================
*/

void VL_SetVGAPlaneMode (void)
{
    int i;

    resolution_t res = { .width = screenWidth, .height = screenHeight, .interlaced = INTERLACE_OFF, .overscan_margin = 0.05};
#ifdef HIRES
    assertf(is_memory_expanded(), "HIRES=1 requires an Expansion Pak");
    res.interlaced = INTERLACE_HALF;  // 480i timings on NTSC, swap every field
    const unsigned display_buffers = 2;
#else
    const unsigned display_buffers = 3;
#endif
    display_init(res, screenBits == 16 ? DEPTH_16_BPP : DEPTH_32_BPP, display_buffers, GAMMA_NONE, FILTERS_RESAMPLE);

    memcpy(UncachedUShortAddr(curpal), gamepal, sizeof gamepal);

    storedScreen = surface_alloc(FMT_CI8, screenWidth, screenHeight);
    screenBuffer = &storedScreen;
    VL_ClearScreen(0);

    screenGrab = surface_alloc(FMT_CI8, screenWidth, screenHeight);

    screenPitch = storedScreen.stride;
    bufferPitch = screenPitch;

    ylookup = SafeMalloc(screenHeight * sizeof(*ylookup));
    pixelangle = SafeMalloc(screenWidth * sizeof(*pixelangle));
    wallheight = SafeMalloc(screenWidth * sizeof(*wallheight));
#if defined(USE_FLOORCEILINGTEX) || defined(USE_CLOUDSKY)
    spanstart = SafeMalloc((screenHeight / 2) * sizeof(*spanstart));
#endif

    for (i = 0; i < screenHeight; i++)
        ylookup[i] = i * bufferPitch;
}

#ifdef HIRES
static struct { int x, y, w, h; } stale_view;
static surface_t *copy_target;
static volatile bool copy_busy;

static void BackCopyDone(void *arg)
{
    copy_busy = false;
}

void VL_WaitBackCopy(surface_t *surface)
{
    if (surface == copy_target)
        while (copy_busy)
            ;
}

static surface_t *OtherCanvas(void)
{
    return screenBuffer == &storedScreen ? &screenGrab : &storedScreen;
}

static surface_t AsPairs(const surface_t *surface)
{
    return surface_make(surface->buffer, FMT_RGBA16, surface->width / 2,
                        surface->height, surface->stride);
}

// With alpha compare off, RGBA16 COPY transfers all 16 bits unchanged.
// Each "pixel" is a pair of CI8 indices, not a converted colour.
static void CopyCanvasRect(const surface_t *src, int x, int y, int w, int h)
{
    if (w > 0 && h > 0)
        rdpq_tex_blit(src, x / 2, y, &(rdpq_blitparms_t){
            .s0 = x / 2, .t0 = y, .width = w / 2, .height = h
        });
}

void VL_BeginBackFrame(bool allow_defer)
{
    if (N64_BeginBackFrame(allow_defer))
    {
        surface_t *next = OtherCanvas();
        N64_WaitScreen(next);
        const surface_t prev = AsPairs(screenBuffer), dest = AsPairs(next);
        const int x = viewscreenx, y = viewscreeny;
        const int right = x + viewwidth, bottom = y + viewheight;
        assert(((x | viewwidth) & 7) == 0);  // Four RGBA16 pixels per COPY group.
        copy_target = next;
        copy_busy = true;
        if (x || y || right != screenWidth || bottom != screenHeight)
        {
            rdpq_attach(&dest, NULL);
            rdpq_set_mode_copy(false);
            CopyCanvasRect(&prev, 0, 0, screenWidth, y);
            CopyCanvasRect(&prev, 0, y, x, viewheight);
            CopyCanvasRect(&prev, right, y, screenWidth - right, viewheight);
            CopyCanvasRect(&prev, 0, bottom, screenWidth, screenHeight - bottom);
            rdpq_detach_cb(BackCopyDone, NULL);
        }
        else
        {
            // Even without a HUD copy, finish the previous view before its
            // sprite cache can be reused.
            rdpq_sync_full(BackCopyDone, NULL);
            rspq_flush();
        }
        screenBuffer = next;
        stale_view = (typeof(stale_view)){ x, y, viewwidth, viewheight };
    }
    N64_ServicePresent();
}

void VL_BackViewDrawn(void)
{
    stale_view.w = 0;
}

void VL_CompleteBackView(void)
{
    if (!stale_view.w)
        return;
    // A single-canvas grab or present before a new view (e.g. death cam)
    // needs the previous view as well as the persistent UI strips.
    const surface_t prev = AsPairs(OtherCanvas()), dest = AsPairs(screenBuffer);
    rdpq_attach(&dest, NULL);
    rdpq_set_mode_copy(false);
    CopyCanvasRect(&prev, stale_view.x, stale_view.y, stale_view.w, stale_view.h);
    rdpq_detach_wait();
    VL_BackViewDrawn();
}
#endif

/*
=============================================================================

						PALETTE OPS

		To avoid snow, do a WaitVBL BEFORE calling these

=============================================================================
*/

/*
=================
=
= VL_ConvertPalette
=
=================
*/

void VL_ConvertPalette(byte *srcpal, uint16_t *destpal, int numColors)
{
    int i;
    color_t c;
    c.a = 255;

    for(i=0; i<numColors; i++)
    {
        c.r = *srcpal++ * 255 / 63;
        c.g = *srcpal++ * 255 / 63;
        c.b = *srcpal++ * 255 / 63;
        destpal[i] = color_to_packed16(c);
    }
}

/*
=================
=
= VL_FillPalette
=
=================
*/

void VL_FillPalette (int red, int green, int blue)
{
    int i;
    uint16_t pal[256];
    uint16_t c = color_to_packed16(RGBA32(red, green, blue, 255));

    for(i=0; i<256; i++)
    {
        pal[i] = c;
    }

    VL_SetPalette(pal, true);
}

//===========================================================================

/*
=================
=
= VL_SetPalette
=
=================
*/

void VL_SetPalette (const uint16_t *palette, bool forceupdate)
{
#ifndef HIRES
    N64_WaitPresent();
#endif
    memcpy(UncachedUShortAddr(curpal), palette, sizeof curpal);
    if (forceupdate)
        VW_UpdateScreen();
}


//===========================================================================

/*
=================
=
= VL_GetPalette
=
=================
*/

void VL_GetPalette (uint16_t *palette)
{
    memcpy(palette, UncachedUShortAddr(curpal), sizeof curpal);
}


//===========================================================================

/*
=================
=
= VL_FadeOut
=
= Fades the current palette to the given color in the given number of steps
=
=================
*/

void VL_FadeOut (int start, int end, int red, int green, int blue, int steps)
{
	int		    i,j,orig,delta;
	uint16_t   *origptr, *newptr;
  color_t origc, newc;

    red = red * 255 / 63;
    green = green * 255 / 63;
    blue = blue * 255 / 63;

	VL_WaitVBL(1);
	VL_GetPalette(palette1);
	memcpy(palette2, palette1, sizeof(uint16_t) * 256);

//
// fade through intermediate frames
//
	for (i=0;i<steps;i++)
	{
		origptr = &palette1[start];
		newptr = &palette2[start];
		for (j=start;j<=end;j++)
		{
			origc = color_from_packed16(*origptr);
			newc = color_from_packed16(*newptr);
			orig = origc.r;
			delta = red-orig;
			newc.r = CLAMP(orig + delta * i / steps, 0, 255);
			orig = origc.g;
			delta = green-orig;
			newc.g = CLAMP(orig + delta * i / steps, 0, 255);
			orig = origc.b;
			delta = blue-orig;
			newc.b = CLAMP(orig + delta * i / steps, 0, 255);
			*newptr = color_to_packed16(newc);
			origptr++;
			newptr++;
		}

		VL_WaitVBL(1);
		VL_SetPalette (palette2, true);
	}

//
// final color
//
	VL_FillPalette (red,green,blue);

	screenfaded = true;
}


/*
=================
=
= VL_FadeIn
=
=================
*/

void VL_FadeIn (int start, int end, uint16_t *palette, int steps)
{
	int i,j,delta;
  color_t c, c1, c2;

	VL_WaitVBL(1);
	VL_GetPalette(palette1);
	memcpy(palette2, palette1, sizeof(uint16_t) * 256);

	c2.a = 255;
//
// fade through intermediate frames
//
	for (i=0;i<steps;i++)
	{
		for (j=start;j<=end;j++)
		{
			c = color_from_packed16(palette[j]);
			c1 = color_from_packed16(palette1[j]);
			delta = c.r-(int)c1.r;
			c2.r = CLAMP(c1.r + delta * i / steps, 0, 255);
			delta = c.g-(int)c1.g;
			c2.g = CLAMP(c1.g + delta * i / steps, 0, 255);
			delta = c.b-(int)c1.b;
			c2.b = CLAMP(c1.b + delta * i / steps, 0, 255);
			palette2[j] = color_to_packed16(c2);
		}

		VL_WaitVBL(1);
		VL_SetPalette(palette2, true);
	}

//
// final color
//
	VL_SetPalette (palette, true);
	screenfaded = false;
}

/*
=============================================================================

							PIXEL OPS

=============================================================================
*/

byte *VL_LockSurface(surface_t *surface)
{
#ifdef HIRES
  N64_WaitScreen(surface);
#else
  N64_WaitPresent();
#endif
  return surface->buffer;
}

void VL_UnlockSurface(surface_t *surface)
{
}

/*
=================
=
= VL_Plot
=
=================
*/

void VL_Plot (int x, int y, int color)
{
    byte *dest;

    assert(x >= 0 && (unsigned) x < screenWidth
            && y >= 0 && (unsigned) y < screenHeight
            && "VL_Plot: Pixel out of bounds!");

    dest = VL_LockSurface(screenBuffer);
    if(dest == NULL) return;

    dest[ylookup[y] + x] = color;

    VL_UnlockSurface(screenBuffer);
}

/*
=================
=
= VL_GetPixel
=
=================
*/

byte VL_GetPixel (int x, int y)
{
    byte col;

    assert_ret(x >= 0 && (unsigned) x < screenWidth
            && y >= 0 && (unsigned) y < screenHeight
            && "VL_GetPixel: Pixel out of bounds!");

    if (!VL_LockSurface(screenBuffer))
        return 0;

    col = ((byte *) screenBuffer->buffer)[ylookup[y] + x];

    VL_UnlockSurface(screenBuffer);

    return col;
}


/*
=================
=
= VL_Hlin
=
=================
*/

void VL_Hlin (unsigned x, unsigned y, unsigned width, int color)
{
    byte *dest;

    assert(x >= 0 && x + width <= screenWidth
            && y >= 0 && y < screenHeight
            && "VL_Hlin: Destination rectangle out of bounds!");

    dest = VL_LockSurface(screenBuffer);
    if(dest == NULL) return;

    memset(dest + ylookup[y] + x, color, width);

    VL_UnlockSurface(screenBuffer);
}


/*
=================
=
= VL_Vlin
=
=================
*/

void VL_Vlin (int x, int y, int height, int color)
{
	byte *dest;

	assert(x >= 0 && (unsigned) x < screenWidth
			&& y >= 0 && (unsigned) y + height <= screenHeight
			&& "VL_Vlin: Destination rectangle out of bounds!");

	dest = VL_LockSurface(screenBuffer);
	if(dest == NULL) return;

	dest += ylookup[y] + x;

	while (height--)
	{
		*dest = color;
		dest += bufferPitch;
	}

	VL_UnlockSurface(screenBuffer);
}


/*
=================
=
= VL_Bar
=
=================
*/

void VL_Bar (int x, int y, int width, int height, int color)
{
    VL_BarScaledCoord(x * UI_SCALE, y * UI_SCALE, width * UI_SCALE, height * UI_SCALE, color);
}

void VL_BarScaledCoord (int scx, int scy, int scwidth, int scheight, int color)
{
	byte *dest;

	assert(scx >= 0 && (unsigned) scx + scwidth <= screenWidth
			&& scy >= 0 && (unsigned) scy + scheight <= screenHeight
			&& "VL_BarScaledCoord: Destination rectangle out of bounds!");

	dest = VL_LockSurface(screenBuffer);
	if(dest == NULL) return;

	dest += ylookup[scy] + scx;

	while (scheight--)
	{
		memset(dest, color, scwidth);
		dest += bufferPitch;
	}
	VL_UnlockSurface(screenBuffer);
}

/*
============================================================================

							MEMORY OPS

============================================================================
*/


/*
===================
=
= VL_DePlaneVGA
=
= Unweave a VGA graphic to simplify drawing
=
===================
*/

void VL_DePlaneVGA (byte *source, int width, int height)
{
    int  x,y,plane;
    word size,pwidth;
    byte *temp,*dest,*srcline;

    size = width * height;

    if (width & 3)
        Quit ("DePlaneVGA: width not divisible by 4!");

    temp = SafeMalloc(size);

//
// munge pic into the temp buffer
//
    srcline = source;
    pwidth = width >> 2;

    for (plane = 0; plane < 4; plane++)
    {
        dest = temp;

        for (y = 0; y < height; y++)
        {
            for (x = 0; x < pwidth; x++)
                *(dest + (x << 2) + plane) = *srcline++;

            dest += width;
        }
    }

//
// copy the temp buffer back into the original source
//
    memcpy (source,temp,size);

    free (temp);
}


/*
=================
=
= VL_MemToScreenScaledCoord
=
= Draws a block of data to the screen.
=
=================
*/

void VL_MemToScreen (byte *source, int width, int height, int x, int y)
{
    VL_MemToScreenScaledCoord(source, width, height, x * UI_SCALE, y * UI_SCALE);
}

#ifdef HIRES
// Coordinates are in framebuffer pixels; the source art is still VGA-sized.
static void BlitUI2x(const byte *source, int pitch, int width, int height, int x, int y)
{
    assert(x >= 0 && x + width * 2 <= screenWidth &&
           y >= 0 && y + height * 2 <= screenHeight);
    byte *dest = VL_LockSurface(screenBuffer);
    dest += ylookup[y] + x;
    for (int row = 0; row < height; ++row)
    {
        byte *next = dest + bufferPitch;
        for (int col = 0; col < width; ++col)
        {
            byte pixel = source[col];
            dest[2 * col] = dest[2 * col + 1] = pixel;
            next[2 * col] = next[2 * col + 1] = pixel;
        }
        source += pitch;
        dest = next + bufferPitch;
    }
    VL_UnlockSurface(screenBuffer);
}
#endif

void VL_MemToScreenScaledCoord (byte *source, int width, int height, int destx, int desty)
{
#ifdef HIRES
    BlitUI2x(source, width, width, height, destx, desty);
#else
    byte *dest;
    int i, j, sci, scj;

    assert(destx >= 0 && destx + width <= screenWidth
            && desty >= 0 && desty + height <= screenHeight
            && "VL_MemToScreenScaledCoord: Destination rectangle out of bounds!");

    dest = VL_LockSurface(screenBuffer);
    if(dest == NULL) return;

    for(j = 0, scj = 0; j < height; j++, scj += 1)
    {
        for(i = 0, sci = 0; i < width; i++, sci += 1)
        {
            byte col = source[(j * width) + i];
            dest[ylookup[scj + desty] + sci + destx] = col;
        }
    }
    VL_UnlockSurface(screenBuffer);
#endif
}

/*
=================
=
= VL_MemToScreenScaledCoord
=
= Draws a part of a block of data to the screen.
= The block has the size origwidth*origheight.
= The part at (srcx, srcy) has the size width*height
= and will be painted to (destx, desty).
=
=================
*/

void VL_MemToScreenScaledCoord2 (byte *source, int origwidth, int origheight, int srcx, int srcy,
                                int destx, int desty, int width, int height)
{
#ifdef HIRES
    BlitUI2x(source + srcy * origwidth + srcx, origwidth, width, height, destx, desty);
#else
    byte *dest;
    int i, j, sci, scj;

    assert(destx >= 0 && destx + width <= screenWidth
            && desty >= 0 && desty + height <= screenHeight
            && "VL_MemToScreenScaledCoord: Destination rectangle out of bounds!");

    dest = VL_LockSurface(screenBuffer);
    if(dest == NULL) return;

    for(j = 0, scj = 0; j < height; j++, scj += 1)
    {
        for(i = 0, sci = 0; i < width; i++, sci += 1)
        {
            byte col = source[((j + srcy) * origwidth) + (i + srcx)];

            dest[ylookup[scj + desty] + sci + destx] = col;
        }
    }
    VL_UnlockSurface(screenBuffer);
#endif
}

//==========================================================================

surface_t *VL_GrabScreen(void)
{
#ifdef HIRES
    VL_CompleteBackView();
    // The second canvas doubles as the fade snapshot once rendering drains.
    surface_t *grab = OtherCanvas();
#else
    surface_t *grab = &screenGrab;
#endif
    N64_WaitPresent();
    memcpy(grab->buffer, screenBuffer->buffer, screenBuffer->height * screenBuffer->stride);
    return grab;
}
