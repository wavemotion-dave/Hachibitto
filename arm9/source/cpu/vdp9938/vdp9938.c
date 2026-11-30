// =====================================================================================
// Copyright (c) 2026 Dave Bernazzani (wavemotion-dave)
//
// Copying and distribution of this emulator, its source code and associated
// readme files, with or without modification, are permitted in any medium without
// royalty provided this copyright notice is used and wavemotion-dave and
// Marat Fayzullin (fMSX core) are thanked profusely.
//
// The Hachibitto emulator is offered as-is, without any warranty. Please see readme.md
// =====================================================================================
#include <nds.h>
#include <stdio.h>
#include <string.h>

#include "../../Hachibitto.h"
#include "../../MSX_generic.h"
#include "../../V9938.h"
#include "../z80/Z80_interface.h"

#include "vdp9938.h"

#define DEBUG_REFRESH(x) //debug[x]++;

volatile u8 bufferZone1[32] = {0};      // In case we ever index out of bounds (we removed some safety checks to speed it up)
u8 XBuf[2][256*224] ALIGN(32) = {0};    // V9938/V9958 screen is 256x224 (for overscan). We double-buffer the output.
volatile u8 bufferZone2[32] = {0};      // In case we ever index out of bounds (we removed some safety checks to speed it up)

#define FLUSH_ROW_START     128         // On direct renders, flush below 128 scanline so we don't get artifacts on the ASYNC transfer to the DS LCD

// -----------------------------------------------------------------------------------------------
// 15-bit (RGB15) output for Screen 8 / 10 / 11 / 12. Completely optional and OFF by default.
// Set myConfig.yjkTrueColor = 1 for the few games that benefit. While it is 1 and the VDP is in Screen 8
// (VDP15_Active()), every Screen 8/10/11/12 line is drawn into XBuf16[] instead of XBuf[] and the
// LCD copy must use XBuf16 (256*224 u16 = 114,688 bytes). Every other mode still uses XBuf[] as before.
// A DS bitmap pixel needs bit 15 set to be visible, so every pixel written here has it set.
// -----------------------------------------------------------------------------------------------
u16 XPal16[16]       __attribute__((aligned(4), section(".dtcm"))) = {0};   // Logical VDP color -> RGB15|0x8000 (YAE pixels and sprites)
u16 XPalReal0_16     __attribute__((section(".dtcm"))) = 0x8000;            // RGB15 twin of XPalReal0
u16 vdp15_pending    __attribute__((section(".dtcm"))) = 0;                 // Full-precision RGB15 color passed from the port 0x9A write to the palette store (0 = none)
u32 Pal15Epoch       __attribute__((section(".dtcm"))) = 0;                 // Bumped on every palette write (YAE rows depend on the palette) RGB15 handed over by write_port_palette()
u16 *Spr15Dst        __attribute__((section(".dtcm"))) = NULL;              // Non-NULL: ColorSpritesScreen8 composites into this RGB15 row
u16 Grb332ToRgb15[256];                                                     // Screen 8 native color byte -> RGB15|0x8000
int  Spr15MinX = 0, Spr15MaxX = 0;                                          // Out: pixel span [min,max) ColorSpritesScreen8 may have written into Spr15Dst
int  Spr15Shift = 0;                                                        //   ...shifted by this many pixels (R#18)

static u8 Expand3to5[8] __attribute__((aligned(4), section(".dtcm"))) = {0,4,9,13,18,22,27,31};
static u8 Expand2to5[4] __attribute__((aligned(4), section(".dtcm"))) = {0,10,21,31};

// ----------------------------------------------------------------------
// Build the lookup table that converts VDP GRB332 pixels to RGB15.
// ----------------------------------------------------------------------
void BuildGrb332LUT(void)
{
    for (int i = 0; i < 256; i++)
    {
        Grb332ToRgb15[i] = ARGB16(1, Expand3to5[(i >> 2) & 7], Expand3to5[(i >> 5) & 7], Expand2to5[i & 3]);
    }
}

// ------------------------------------------------------------------------------------
// Fill n RGB15 pixels (not inlined, not ITCM - only used by the optional 15-bit path)
// ------------------------------------------------------------------------------------
__attribute__((noinline)) static void Fill16(u16 *d, u16 v, int n)
{
    if (n <= 0) return;
    if ((uintptr_t)d & 2) { *d++ = v; n--; }
    u32 w = (u32)v | ((u32)v << 16);
    u32 *d32 = (u32 *)d;
    for (; n >= 2; n -= 2) *d32++ = w;
    if (n) *(u16 *)d32 = v;
}

u8 XPal[256]                __attribute__((aligned(4), section(".dtcm"))) = {0};  // Expanded palette entries used by the 8-bit rendering paths
u8 XPalReal0                __attribute__((section(".dtcm"))) = 0;                // Genuinely programmed color for slot 0, independent of TP substitution
u8 ALatch                   __attribute__((section(".dtcm"))) = 0;                // First byte latched while writing VDP registers or palette data
u8 OH                       __attribute__((section(".dtcm"))) = 0;                // Sprite height in pixels
u8 IH                       __attribute__((section(".dtcm"))) = 0;                // Height mask used for sprite Y-coordinate checks
u32 frame_number            __attribute__((section(".dtcm"))) = 0;                // Counts every emulated frame, including skipped frames
u32 drawn_frame_number      __attribute__((section(".dtcm"))) = 0;                // Counts frames actually drawn
u8 CurrentEpochSaved        __attribute__((section(".dtcm"))) = 0;                // Saved sprite and row-cache epoch
u8 msx_irq_pending          __attribute__((section(".dtcm"))) = 0;                // Bitmask for the pending VDP interrupt sources
u8 palette_latch            __attribute__((section(".dtcm"))) = 0;                // Tracks the first or second palette-port byte
u16 screenPanX              __attribute__((section(".dtcm"))) = 0;                // Horizontal pan in output pixels: 0, 2, 4, ... 256
u8 overscan_trick           __attribute__((section(".dtcm"))) = 0;                // Set to 1 if a game bypasses VSYNC
u8 vdp_type                 __attribute__((section(".dtcm"))) = VDP_9958;         // Emulated VDP model

static u8 frame_draw_mask[3][16]   __attribute__((section(".dtcm"))) = {
                            {1,1,1,1,1,1,1,1,   1,1,1,1,1,1,1,1},  // No frameskip: 100% (every frame drawn)
                            {1,1,0,0,1,1,0,0,   1,1,0,0,1,1,0,0},  // Light: 50% (we draw two consecutive and skip two consecutive)
                            {1,0,0,1,0,0,1,0,   0,1,0,0,1,0,0,1},  // Heavy: 37% frames drawn
                        };

static u8 Screen8SpriteByteLUT[256] __attribute__((section(".dtcm"))) =
{
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255,
      0,  1, 12, 13,192,193,204,205,157,  3, 28, 31,224,227,252,255
};

// -----------------------------------------------------------------------
// Per-scanline "has a sprite already written here" mask, aligned 1:1
// with ZBuf's addressing (P = ZBuf + AT[1] + 0/32, plus up to +31 for
// widened sprites -> max index 255+32+31 = 318, so 320 bytes covers it). 
// -----------------------------------------------------------------------
u8  OccBuf[320]             __attribute__((section(".dtcm")));
u16 nibbleLUT16[256]        __attribute__((section(".dtcm")));
u32 Screen2NibbleMask[16]   __attribute__((section(".dtcm")));
u16 nibbleLUTPal[256]       __attribute__((section(".dtcm")));

// ------------------------------------------------------------------------------
// Full build of the Palette Look-up-Table: call once after XPal is initialized.
// ------------------------------------------------------------------------------
void RebuildPalLUT(void)
{
    for (int i = 0; i < 256; i++)
    {
        nibbleLUTPal[i] = (u16)(XPal[i >> 4] | ((u16)XPal[i & 15] << 8));
    }
}

// -------------------------------------------------------
// Call after any store to XPal[idx] where idx is 0..15.
// Only the 31 entries that use that color change.
// -------------------------------------------------------
ITCM_CODE void PalLutUpdate(u8 idx)
{
    if (idx > 15) return;

    u16 v = XPal[idx];
    for (int j = 0; j < 16; j++)
    {
        u16 c = XPal[j];
        nibbleLUTPal[(idx << 4) | j] = v | (c << 8);   // idx is the left pixel
        nibbleLUTPal[(j << 4) | idx] = c | (v << 8);   // idx is the right pixel
    }
}


// ----------------------------------------------------------------------
// Handle transparency setup for the active VDP screen mode.
// ----------------------------------------------------------------------
inline void handle_transparency(void)
{
    if (ScrMode < 4)
    {
        /*
         * Legacy modes use XPal[0] == 0 as the sprite transparency
         * sentinel.  Do NOT put the background color in XPal[0].
         *
         * Instead, make DS palette slot 0 the visible background
         * color for pixels whose logical VDP color is 0.
         *
         * Logical color 0 maps to our real-black slot 4.
         */
        u8 bg_index = BGColor ? XPal[BGColor] : 4;

        BG_PALETTE[0] = BG_PALETTE[bg_index];
        XPal[0] = 0;
    }
    else // Non-Legacy modes require that palette entry 0 is BLACK
    {
        BG_PALETTE[0] = RGB15(0,0,0);

        u8 new_bg_color = (!BGColor || (VDP[8] & 0x20)) ? XPalReal0 : XPal[BGColor];
        XPal[0] = new_bg_color;
    }

    // RGB15 twin (only the 15-bit Screen 8/10/11/12 path reads this)
    XPal16[0] = (!BGColor || (VDP[8] & 0x20)) ? XPalReal0_16 : XPal16[BGColor];

    PalLutUpdate(0);
}

// ----------------------------------------------------------------------
// Store a palette entry and update the active 8-bit and 15-bit palettes.
// ----------------------------------------------------------------------
void vdp_9938_write_palette(u8 index, u8 color_grb)
{
    // Full 3-3-3 color if write_port_palette() handed one over, otherwise derive it from the GRB332 byte
    u16 c15 = vdp15_pending ? vdp15_pending : Grb332ToRgb15[color_grb];
    vdp15_pending = 0;
    if (c15 != (index ? XPal16[index & 15] : XPalReal0_16))   // Only a real change invalidates the YAE row cache
        Pal15Epoch++;

    if (index == 0)
    {
        XPalReal0 = color_grb;
        XPalReal0_16 = c15;
        handle_transparency();
    }
    else
    {
        u8 new_color = color_grb ? color_grb : 4;    // Never land back on transparency.  Index 4 is our black.
        XPal[index] = new_color;
        XPal16[index & 15] = c15;
        PalLutUpdate(index);
    }
}

// -------------------------------------------------------------------------------------------------
// Note that in real hardware, Port 0x9A shares the same 'first byte' register with ports 0x9A and
// 0x99 and so that is handled here by reuse of ALatch. They do use separate flip-flops however.
// -------------------------------------------------------------------------------------------------
void write_port_palette(uint8_t data)
{
    if (!palette_latch)
    {
        // First Byte: Red (bits 6-4) and Blue (bits 2-0)
        ALatch = data;
        palette_latch = true;
    }
    else
    {
        // ----------------------------------------
        // We need to get this into GGGRRRBB format
        // ----------------------------------------

        // Second Byte: Green (bits 2-0)
        uint8_t index = VDP[16] & 0x0F;
        uint8_t color_grb = ((ALatch & 0x70) >> 2) | ((ALatch>>1) & 3) | ((data & 7) << 5);

        // The real MSX2 palette is 3-3-3 bits. Expand it to 5-5-5 for the 15-bit path.
        vdp15_pending = ARGB16(1, Expand3to5[(ALatch >> 4) & 7], Expand3to5[data & 7], Expand3to5[ALatch & 7]);

        vdp_9938_write_palette(index, color_grb);

        // Auto-increment Palette Register index R#16
        VDP[16] = (VDP[16] + 1) & 0x0F;
        palette_latch = false;
    }
}

// ----------------------------------------------------------------------
// Build the 16-bit nibble lookup used for packed palette pixels.
// ----------------------------------------------------------------------
void BuildNibbleLUT(void)
{
    for (int i = 0; i < 256; i++)
    {
        nibbleLUT16[i] = ((i >> 4) & 0x0F) | ((i & 0x0F) << 8);
    }
}

// --------------------------------------------------------------------------
// Build the lookup table that maps each byte pair to packed palette values.
// --------------------------------------------------------------------------
void BuildLutTablehh(void)
{
    /*
     * Screen 1/2 nibble masks.
     *
     * These correspond to the byte positions used by the
     * old 16K lutTablehh[]:
     *
     * bit 3 -> byte 0
     * bit 2 -> byte 1
     * bit 1 -> byte 2
     * bit 0 -> byte 3
     */
    for (int i=0; i<16; i++)
    {
        Screen2NibbleMask[i] =
            ((i & 0x08) ? 0x000000FF : 0) |
            ((i & 0x04) ? 0x0000FF00 : 0) |
            ((i & 0x02) ? 0x00FF0000 : 0) |
            ((i & 0x01) ? 0xFF000000 : 0);
    }
}

// ----------------------------------------------------------------------
// When an IRQ fires, we call this so we can manage the two independent
// possible interrupt requests. One is for the VSync at the end of a
// frame and the other is the VDP Line Interrupt.
// ----------------------------------------------------------------------
void SetVDPIRQ(u8 bit, u8 set)
{
    if (set) msx_irq_pending |= bit;
    else     msx_irq_pending &= ~bit;
    CPU.IRequest = msx_irq_pending ? INT_RST38 : INT_NONE;
}

// ---------------------------------------------------------------------------------------
// Screen handlers and masks for VDP table address registers.
// Screen modes are confusing as different documentation (MSX, Coleco, VDP manuals, etc)
// all seem to refer to 'Modes' vs 'Screens' vs more colorful names for the modes
// plus there are the undocumented modes. So I've done my best to comment using
// all of the names you will find out there in the wild world of VDP documentation!
// ---------------------------------------------------------------------------------------
tScrMode SCR[MAXSCREEN+1] __attribute__((section(".dtcm")))  = {
                // R2,  R3,  R4,  R5,  M2,  M3,  M4,  M5
  { RefreshLine0, 0x7F,0x00,0x3F,0x00,0x00,0x00,0x00,0x00 }, /* SCR 0:  TEXT 40x24  */
  { RefreshLine1, 0x7F,0xFF,0x3F,0xFF,0x00,0x00,0x00,0x00 }, /* SCR 1:  TEXT 32x24  */
  { RefreshLine2, 0x7F,0x80,0x3C,0xFF,0x00,0x7F,0x03,0x00 }, /* SCR 2:  BLK 256x192 */
  { RefreshLine3, 0x7F,0x00,0x3F,0xFF,0x00,0x00,0x00,0x00 }, /* SCR 3:  64x48x16    */
  { RefreshLine4, 0x7F,0x80,0x3C,0xFC,0x00,0x7F,0x03,0x03 }, /* SCR 4:  BLK 256x192 */
  { RefreshLine5, 0x60,0x00,0x00,0xFC,0x1F,0x00,0x00,0x03 }, /* SCR 5:  256x192x16  */
  { RefreshLine6, 0x60,0x00,0x00,0xFC,0x1F,0x00,0x00,0x03 }, /* SCR 6:  512x192x4   */
  { RefreshLine7, 0x20,0x00,0x00,0xFC,0x1F,0x00,0x00,0x03 }, /* SCR 7:  512x192x16  */
  { RefreshLine8, 0x20,0x00,0x00,0xFC,0x1F,0x00,0x00,0x03 }, /* SCR 8:  256x192x256 */
  { RefreshLine80,0x7C,0xF8,0x3F,0x00,0x03,0x07,0x00,0x00 }, /* SCR 0:  80 Columns  */
};

void (*RefreshLine)(u8 uY) __attribute__((section(".dtcm"))) = RefreshLine0;


// -------------------------------------------------------------
// The 16 standard colors used by VDP9938/TMS9928 VDP chips.
// -------------------------------------------------------------
u8 VDP9918A_palette[16 * 3] = {
    0x00,    0x00,    0x00,    //  0: Transparent
    0x01,    0x01,    0x01,    //  1: Black
    0x20,    0xC0,    0x20,    //  2: Medium green
    0x60,    0xE0,    0x60,    //  3: Light green
    0x20,    0x20,    0xE0,    //  4: Dark blue
    0x40,    0x60,    0xE0,    //  5: Light blue
    0xA0,    0x20,    0x20,    //  6: Dark red
    0x40,    0xC0,    0xE0,    //  7: Cyan
    0xE0,    0x20,    0x20,    //  8: Medium red
    0xE0,    0x60,    0x60,    //  9: Light red
    0xC0,    0xC0,    0x20,    // 10: Dark yellow
    0xC0,    0xC0,    0x80,    // 11: Light yellow
    0x20,    0x80,    0x20,    // 12: Dark green
    0xC0,    0x40,    0xA0,    // 13: Magenta
    0xA0,    0xA0,    0xA0,    // 14: Gray
    0xE0,    0xE0,    0xE0,    // 15: White
};

u8 VDP9958_RegisterMasks[] __attribute__((section(".dtcm"))) = { 0x7e,0x7f,0x7f,0xff,0x3f,0xff,0x3f,0xff,
                                                             0xfb,0xbf,0x07,0x03,0xff,0xff,0x07,0x0f,
                                                             0x0f,0xbf,0xff,0xff,0x3f,0x3f,0x3f,0xff,
                                                             0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff, // V9958 only but we allow even in V9938
                                                             0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                                                             0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                                                             0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
                                                             0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff };

u8 VDP9918_RegisterMasks[] __attribute__((section(".dtcm"))) = { 0x03,0xfb,0x0f,0xff,0x07,0x7f,0x07,0xff, // To match the older TMS9918A
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                                                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00 };

byte SprHeights[4] __attribute__((section(".dtcm"))) = { 8,16,16,32 };

u8 VDP_Memory[0x20000] ALIGN(32) ={0};                      // VDP video memory... 128K for VDP9938 support

u16 CurLine         __attribute__((section(".dtcm")));      // Current scanline
u8 VDP[64]          __attribute__((section(".dtcm")));      // VDP Registers
u8 VDPStatus[10]    __attribute__((section(".dtcm")));      // VDP Status Registers
u8 VDPDlatch        __attribute__((section(".dtcm")));      // VDP register D Latch
u16 VAddr           __attribute__((section(".dtcm")));      // VDP Video Address (Will be a 17-bit VDP9938 addresses via VPAGE[])
u8 *VPAGE           __attribute__((section(".dtcm")));      // VDP Video Page (to allow up to 128K support)
u8 *VPAGE8          __attribute__((section(".dtcm")));      // VDP Video Page (specific to interlaced Screen 8)
u8 VDPCtrlLatch     __attribute__((section(".dtcm")));      // VDP control latch key
u8 *ChrGen          __attribute__((section(".dtcm")));      // VDP tables (screens)
u8 *ChrTab          __attribute__((section(".dtcm")));      // VDP tables (screens)
u8 *ColTab          __attribute__((section(".dtcm")));      // VDP tables (screens)
u8 *SprGen          __attribute__((section(".dtcm")));      // VDP tables (sprites)
u8 *SprTab          __attribute__((section(".dtcm")));      // VDP tables (sprites)
u8 ScrMode          __attribute__((section(".dtcm")));      // Current screen mode
u8 FGColor          __attribute__((section(".dtcm")));      // Foreground Color
u8 BGColor          __attribute__((section(".dtcm")));      // Background Color

// ----------------------------------------------------------------------
// Sprite and character masks for the VDP.
// ----------------------------------------------------------------------
u32 ChrTabM     __attribute__((section(".dtcm"))) = 0x3FFF;
u32 ColTabM     __attribute__((section(".dtcm"))) = 0x3FFF;
u32 ChrGenM     __attribute__((section(".dtcm"))) = 0x3FFF;
u32 SprTabM     __attribute__((section(".dtcm"))) = 0x3FFF;

// ----------------------------------------------------------------------
// Check for sprite collisions and return 1 if any overlap is found.
// ----------------------------------------------------------------------
ITCM_CODE byte CheckSprites(void)
{
  unsigned int I,J,LS,LD;
  byte *S,*D,*PS,*PD,*T;
  int DH,DV;

  /* Find valid, displayed sprites */
  DV = VDP9938_Sprites16 ? -16:-8;
  for(I=J=0,S=SprTab;(I<32)&&(S[0]!=208);++I,S+=4)
  {
    if(((S[0]<191)||(S[0]>255+DV))&&((int)S[1]-(S[3]&0x80? 32:0)>DV))  J|=1<<I;
  }

  // ------------------------------------------------------------------
  // Run through all displayed sprites and see if there is any overlap.
  // This is a bit CPU intensive - we check vertical overlap first as
  // it's a bit faster to see if these have any chance of collision.
  // ------------------------------------------------------------------
  if(VDP9938_Sprites16)
  {
    for(S=SprTab;J;J>>=1,S+=4)
      if(J&1)
        for(I=J>>1,D=S+4;I;I>>=1,D+=4)
          if(I&1)
          {
            DV=(int)S[0]-(int)D[0]; // Check if these sprites might coincide vertically
            if((DV<16)&&(DV>-16))
            {
              DH=(int)S[1]-(int)D[1]-(S[3]&0x80? 32:0)+(D[3]&0x80? 32:0);
              if((DH<16)&&(DH>-16)) // Check if these sprites might coincide horizontally
              {
                PS=SprGen+((int)(S[2]&0xFC)<<3);
                PD=SprGen+((int)(D[2]&0xFC)<<3);
                if(DV>0) PD+=DV; else { DV=-DV;PS+=DV; }
                if(DH<0) { DH=-DH;T=PS;PS=PD;PD=T; }
                while(DV<16)
                {
                  LS=((unsigned int)PS[0]<<8)+PS[16];
                  LD=((unsigned int)PD[0]<<8)+PD[16];
                  if(LD&(LS>>DH)) break;
                  else { ++DV;++PS;++PD; }
                }
                if(DV<16) return(1);
              }
            }
          }
  }
  else
  {
    for(S=SprTab;J;J>>=1,S+=4)
      if(J&1)
        for(I=J>>1,D=S+4;I;I>>=1,D+=4)
          if(I&1)
          {
            DV=(int)S[0]-(int)D[0];
            if((DV<8)&&(DV>-8))
            {
              DH=(int)S[1]-(int)D[1]-(S[3]&0x80? 32:0)+(D[3]&0x80? 32:0);
              if((DH<8)&&(DH>-8))
              {
                PS=SprGen+((int)S[2]<<3);
                PD=SprGen+((int)D[2]<<3);
                if(DV>0) PD+=DV; else { DV=-DV;PS+=DV; }
                if(DH<0) { DH=-DH;T=PS;PS=PD;PD=T; }
                while((DV<8)&&!(*PD&(*PS>>DH))) { ++DV;++PS;++PD; }
                if(DV<8) return(1);
              }
            }
          }
  }

  /* No collision */
  return(0);
}


// ----------------------------------------------------------------------
// Scan sprites for a scanline, updating the mask and 5th-sprite status.
// ----------------------------------------------------------------------
ITCM_CODE int ScanSprites(byte Y, unsigned int *Mask)
{
    byte *AT;
    u8 sprite,MS,S5;
    s16 K;

    // Assume no sprites shown - we OR in a '1' for each visible sprite
    *Mask = 0x00000000;

    // Must have MODE1+ and screen enabled - otherwise no sprites rendered
    if(!ScrMode || !VDP9938_ScreenON)
    {
        return(-1);
    }

    s16 fifth_sprite_num =-1;                   // Used to detect the 5th sprite on a line
    AT = SprTab;                                // Pointer to the sprite table in VDP memory
    MS = (myConfig.maxSprites ? 32:4)+1;        // We either render 4 sprites (normal - this is how an 9918 would work) or 32 sprites (enhanced mode for emulation only)
    S5 = 5;                                     // We always want to trap on the 5th sprite
    u8 last = 31;                               // The last sprite number is 31 but we may break early if Y==208

    // ------------------------------------------------------------------
    // Scan through all possible 32 sprites to see what's being shown...
    // ------------------------------------------------------------------
    for(sprite=0;sprite<32;++sprite,AT+=4)
    {
        K=AT[0];                            // K = sprite Y coordinate
        if(K==208) {last=sprite; break;}    // Iteration terminates if Y=208 and we save the last scanned sprite
        if(K>256-IH) K-=256;                // Y coordinate may be negative

        // -------------------------------------------------------------------------------------------
        // Mark all valid sprites with 1s, break at MaxSprites. Track last scanned sprite for 5S num
        // At first this looked wrong as if it was off by 1 for comparing the Y (scanline) number
        // with the sprite Y coordinate but the Y position is tricky. A coordinate of 0 means draw
        // at the first pixel line (one below the top-most pixel line of the screen). A 255 means
        // draw at the 0th top-most pixel line of the screen. Y positions below 255 but above 208 are
        // negative indexes which allow for the sprite to be positioned partially cropped at the top.
        // Finally, the reason 208 was chosen by TI as the sentinal value is that it's 16 pixels below
        // the lowest pixel row of 192 and the sprite would be completely off-screen. Tricky...
        // -------------------------------------------------------------------------------------------
        if((Y>K)&&(Y<=K+OH))
        {
            // If we exceed four sprites per line, set 5th sprite number
            if(!--S5) fifth_sprite_num = sprite;

            // If we exceed maximum number of sprites per line, stop here
            if(!--MS) break;

            // Mark sprite as ready to draw
            *Mask |= (1<<sprite);
        }
    }

    // ------------------------------------------------------------------------
    // The if a 5th  sprite was found on this line, we check to see if we've
    // already got a 5th sprite latched and if not, we will set this sprite as
    // the fifth sprite. The 5th sprite flag will be cleared on status read.
    // ------------------------------------------------------------------------
    if ((VDPStatus[0] & VDP9938_STAT_5THSPR) == 0) // If the 5S flag is not already latched
    {
        if (fifth_sprite_num != -1) // If we have a 5th sprite number detected
        {
            VDPStatus[0] &= ~VDP9938_STAT_5THNUM;                      // Clear out any previous sprite number
            VDPStatus[0] |= (VDP9938_STAT_5THSPR | fifth_sprite_num);  // Set the 5th sprite flag and number
        }
        else // This is undocumented behavior but a real VDP will behave like this and Miner 2049er will rely on it
        {
            VDPStatus[0] &= ~VDP9938_STAT_5THNUM;      // Clear out any previous sprite number
            VDPStatus[0] |= last;                      // Set the 5th sprite number to the last scanned sprite on the line (the one with Y==208 or else sprite 31)
        }
    }

  // Return last scanned sprite - the caller's Mask is also filled in with a list of all shown sprites
  return(sprite-1);
}


// ----------------------------------------------------------------------
// Refresh sprites into the active frame buffer for a physical scanline.
// ----------------------------------------------------------------------
void RefreshSprites(register byte Y)
{
  register byte *PT,*AT;
  register byte *P,*T,C;
  register int L,K,N;
  unsigned int M;

  /*
   * R23/VScroll moves the logical scanline through the
   * sprite coordinate system.
   *
   * Keep Y as the physical XBuf[drawn_frame_number&1] destination row.
   */
  register byte spriteY = Y + VScroll;

  /* Find sprites to show using the scrolled scanline */
  N = ScanSprites(spriteY,&M);
  if((N<0) || !M) return;

  /* Still draw into the actual physical output row */
  T = XBuf[drawn_frame_number&1] + 256*Y;
  AT = SprTab+(N<<2);

  /* For each possibly shown sprite... */
  for( ; N>=0 ; --N, AT-=4)
  {
    if(M&(1<<N))
    {
      C=AT[3];
      L=C&0x80? AT[1]-32:AT[1];
      C&=0x0F;
      C=XPal[C];

      if((L<256) && (L>-OH) && C)
      {
        K=AT[0];
        if(K>256-IH) K-=256;

        P=T+L;

        /*
         * Calculate the sprite pattern row using the
         * scrolled/logical scanline, not physical Y.
         */
        K=spriteY-K-1;

        PT=SprGen
           +((int)(IH>8? (AT[2]&0xFC):AT[2])<<3)
           +(OH>IH?(K>>1):K);

        /* Mask 1: clip left sprite boundary */
        K=L>=0?0xFFFF:
          (0x10000>>(OH>IH?(-L>>1):-L))-1;

        /* Mask 2: clip right sprite boundary */
        L+=(int)OH-257;
        if(L>=0)
        {
          L=(IH>8?0x0002:0x0200)
            <<(OH>IH?(L>>1):L);
          K&=~(L-1);
        }

        /* Get and clip sprite data */
        K&=((int)PT[0]<<8)|(IH>8?PT[16]:0x00);

        if(OH>IH)
        {
          /* Big (zoomed) sprite */

          if(K&0xFF00)
          {
            if(K&0x8000) P[1]=P[0]=C;
            if(K&0x4000) P[3]=P[2]=C;
            if(K&0x2000) P[5]=P[4]=C;
            if(K&0x1000) P[7]=P[6]=C;
            if(K&0x0800) P[9]=P[8]=C;
            if(K&0x0400) P[11]=P[10]=C;
            if(K&0x0200) P[13]=P[12]=C;
            if(K&0x0100) P[15]=P[14]=C;
          }

          if(K&0x00FF)
          {
            if(K&0x0080) P[17]=P[16]=C;
            if(K&0x0040) P[19]=P[18]=C;
            if(K&0x0020) P[21]=P[20]=C;
            if(K&0x0010) P[23]=P[22]=C;
            if(K&0x0008) P[25]=P[24]=C;
            if(K&0x0004) P[27]=P[26]=C;
            if(K&0x0002) P[29]=P[28]=C;
            if(K&0x0001) P[31]=P[30]=C;
          }
        }
        else
        {
          /* Normal (unzoomed) sprite */

          if(K&0xFF00)
          {
            if(K&0x8000) P[0]=C;
            if(K&0x4000) P[1]=C;
            if(K&0x2000) P[2]=C;
            if(K&0x1000) P[3]=C;
            if(K&0x0800) P[4]=C;
            if(K&0x0400) P[5]=C;
            if(K&0x0200) P[6]=C;
            if(K&0x0100) P[7]=C;
          }

          if(K&0x00FF)
          {
            if(K&0x0080) P[8]=C;
            if(K&0x0040) P[9]=C;
            if(K&0x0020) P[10]=C;
            if(K&0x0010) P[11]=C;
            if(K&0x0008) P[12]=C;
            if(K&0x0004) P[13]=C;
            if(K&0x0002) P[14]=C;
            if(K&0x0001) P[15]=C;
          }
        }
      }
    }
  }
}

// ----------------------------------------------------------------------
// Render and color sprites for Screens 4 through 8 into ZBuf.
// ----------------------------------------------------------------------
ITCM_CODE void ColorSprites(uint8_t Y, u8 *ZBuf)
{
  static const uint8_t SprHeights[4] = { 8,16,16,32 };
  uint8_t C,IH,OH,J,OrThem;
  uint8_t *P,*PT,*AT,*O;
  int L,K;
  unsigned int M;

  // Local copy is slightly faster than a global fetch...
  u8 CurrentEpoch = (++CurrentEpochSaved);

  /* SPR_SET: unconditional overwrite (background OR earlier-sprite pixel),
     and record that this pixel now holds sprite data.
     SPR_OR:   only really OR if a sprite already touched this pixel this
               line; otherwise it's the first sprite content here, so
               overwrite (never OR against raw background). */
#define SPR_SET(n) do{ P[n]=C; O[n]=CurrentEpoch; }while(0)
#define SPR_OR(n)  do{ if(O[n]==CurrentEpoch) P[n]|=C; else { P[n]=C; O[n]=CurrentEpoch; } }while(0)
#define SPR_SET16(n) do{ *(u16 *)(P+n) = (u16)C | ((u16)C<<8); *(u16 *)(O+n) = (u16)CurrentEpoch | ((u16)CurrentEpoch<<8); }while(0)

  /* No extra sprites yet */
  VDPStatus[0]&=~0x5F;

  if(SpritesOFF) return;

  /* Assign initial values before counting */
  OrThem = 0x00;
  OH = SprHeights[VDP[1]&0x03];
  IH = SprHeights[VDP[1]&0x02];
  AT = SprTab-4;
  C  = MAXSPRITE2+1;
  M  = 0;

  /* Count displayed sprites */
  for(L=0;L<32;++L)
  {
    M<<=1;AT+=4;              /* Iterating through SprTab      */
    K=AT[0];                  /* Read Y from SprTab            */
    if(K==216) break;         /* Iteration terminates if Y=216 */
    K=(uint8_t)(K-VScroll);   /* Sprite's actual Y coordinate  */
    if(K>256-IH) K-=256;      /* Y coordinate may be negative  */

    /* Mark all valid sprites with 1s, break at MAXSPRITE2 sprites */
    if((Y>K)&&(Y<=K+OH))
    {
      /* If we exceed the maximum number of sprites per line... */
      if(!--C)
      {
        /* Set 9thSprite flag in the VDP status register */
        VDPStatus[0]|=0x40;
        /* Stop drawing sprites, unless all-sprites option enabled */
        if (!myConfig.maxSprites) break;
      }

      /* Mark sprite as ready to draw */
      M|=1;
    }
  }

  /* Mark last checked sprite (9th in line, Y=216, or sprite #31) */
  VDPStatus[0]|=L<32? L:31;

  u8 zeroNotTransparent = (VDP[8]&0x20); // Zero index is a real color.. we can use BG_PALETTE[16]

  const u8 g5 = (ScrMode == 6);   // Screen 6: color code = even/odd dot pair

  /* Draw all marked sprites */
  for(;M;M>>=1,AT-=4)
    if(M&1)
    {
      K=(uint8_t)(AT[0]-VScroll); /* K = sprite Y coordinate */
      if(K>256-IH) K-=256;        /* Y coordinate may be negative */

      J=Y-K-1;
      J = OH>IH? (J>>1):J;
      C=SprTab[-0x0200+((AT-SprTab)<<2)+J];
      OrThem|=C&0x40;

      if((C&0x0F) || zeroNotTransparent)
      {
        PT = SprGen+((int)(IH>8? AT[2]&0xFC:AT[2])<<3)+J;

        int spriteX = AT[1];

        // Align sprites to the background's 2-pixel scroll quantization.
        // Prevents 1-pixel sprite jitter in Manbow 2 during horizontal scrolling.
        if ((HAdjust & 1)) spriteX = (spriteX+1) & ~1;

        P=ZBuf+spriteX+(C&0x80? 0:32);
        O=OccBuf+spriteX+(C&0x80? 0:32);
        C&=0x0F;
        if (g5) C = (C >> 2) & 3; // Screen 6 decimation
        J=PT[0];

        if(OrThem&0x20)
        {
          if(OH>IH)
          {
            if (J)
            {
                if(J&0x80) { SPR_OR(0);SPR_OR(1); }
                if(J&0x40) { SPR_OR(2);SPR_OR(3); }
                if(J&0x20) { SPR_OR(4);SPR_OR(5); }
                if(J&0x10) { SPR_OR(6);SPR_OR(7); }
                if(J&0x08) { SPR_OR(8);SPR_OR(9); }
                if(J&0x04) { SPR_OR(10);SPR_OR(11); }
                if(J&0x02) { SPR_OR(12);SPR_OR(13); }
                if(J&0x01) { SPR_OR(14);SPR_OR(15); }
            }
            if(IH>8)
            {
              J=PT[16];
              if (J)
              {
                  if(J&0x80) { SPR_OR(16);SPR_OR(17); }
                  if(J&0x40) { SPR_OR(18);SPR_OR(19); }
                  if(J&0x20) { SPR_OR(20);SPR_OR(21); }
                  if(J&0x10) { SPR_OR(22);SPR_OR(23); }
                  if(J&0x08) { SPR_OR(24);SPR_OR(25); }
                  if(J&0x04) { SPR_OR(26);SPR_OR(27); }
                  if(J&0x02) { SPR_OR(28);SPR_OR(29); }
                  if(J&0x01) { SPR_OR(30);SPR_OR(31); }
              }
            }
          }
          else
          {
            if (J)
            {
                if(J&0x80) SPR_OR(0);
                if(J&0x40) SPR_OR(1);
                if(J&0x20) SPR_OR(2);
                if(J&0x10) SPR_OR(3);
                if(J&0x08) SPR_OR(4);
                if(J&0x04) SPR_OR(5);
                if(J&0x02) SPR_OR(6);
                if(J&0x01) SPR_OR(7);
            }
            if(IH>8)
            {
              J=PT[16];
              if (J)
              {
                  if(J&0x80) SPR_OR(8);
                  if(J&0x40) SPR_OR(9);
                  if(J&0x20) SPR_OR(10);
                  if(J&0x10) SPR_OR(11);
                  if(J&0x08) SPR_OR(12);
                  if(J&0x04) SPR_OR(13);
                  if(J&0x02) SPR_OR(14);
                  if(J&0x01) SPR_OR(15);
              }
            }
          }
        }
        else
        {
          if(OH>IH)
          {
            if (J)
            {
                if ((u32)P&1)
                {
                    if(J&0x80) { SPR_SET(0);SPR_SET(1); }
                    if(J&0x40) { SPR_SET(2);SPR_SET(3); }
                    if(J&0x20) { SPR_SET(4);SPR_SET(5); }
                    if(J&0x10) { SPR_SET(6);SPR_SET(7); }
                    if(J&0x08) { SPR_SET(8);SPR_SET(9); }
                    if(J&0x04) { SPR_SET(10);SPR_SET(11); }
                    if(J&0x02) { SPR_SET(12);SPR_SET(13); }
                    if(J&0x01) { SPR_SET(14);SPR_SET(15); }
                }
                else
                {
                    if(J&0x80) { SPR_SET16(0);  }
                    if(J&0x40) { SPR_SET16(2);  }
                    if(J&0x20) { SPR_SET16(4);  }
                    if(J&0x10) { SPR_SET16(6);  }
                    if(J&0x08) { SPR_SET16(8);  }
                    if(J&0x04) { SPR_SET16(10); }
                    if(J&0x02) { SPR_SET16(12); }
                    if(J&0x01) { SPR_SET16(14); }
                }
            }
            if(IH>8)
            {
              J=PT[16];
              if (J)
              {
                if ((u32)P&1)
                {
                  if(J&0x80) { SPR_SET(16);SPR_SET(17); }
                  if(J&0x40) { SPR_SET(18);SPR_SET(19); }
                  if(J&0x20) { SPR_SET(20);SPR_SET(21); }
                  if(J&0x10) { SPR_SET(22);SPR_SET(23); }
                  if(J&0x08) { SPR_SET(24);SPR_SET(25); }
                  if(J&0x04) { SPR_SET(26);SPR_SET(27); }
                  if(J&0x02) { SPR_SET(28);SPR_SET(29); }
                  if(J&0x01) { SPR_SET(30);SPR_SET(31); }
                }
                else
                {
                  if(J&0x80) { SPR_SET16(16); }
                  if(J&0x40) { SPR_SET16(18); }
                  if(J&0x20) { SPR_SET16(20); }
                  if(J&0x10) { SPR_SET16(22); }
                  if(J&0x08) { SPR_SET16(24); }
                  if(J&0x04) { SPR_SET16(26); }
                  if(J&0x02) { SPR_SET16(28); }
                  if(J&0x01) { SPR_SET16(30); }
                }
              }
            }
          }
          else
          {
            if (J)
            {
                if(J&0x80) SPR_SET(0);
                if(J&0x40) SPR_SET(1);
                if(J&0x20) SPR_SET(2);
                if(J&0x10) SPR_SET(3);
                if(J&0x08) SPR_SET(4);
                if(J&0x04) SPR_SET(5);
                if(J&0x02) SPR_SET(6);
                if(J&0x01) SPR_SET(7);
            }
            if(IH>8)
            {
              J=PT[16];
              if (J)
              {
                  if(J&0x80) SPR_SET(8);
                  if(J&0x40) SPR_SET(9);
                  if(J&0x20) SPR_SET(10);
                  if(J&0x10) SPR_SET(11);
                  if(J&0x08) SPR_SET(12);
                  if(J&0x04) SPR_SET(13);
                  if(J&0x02) SPR_SET(14);
                  if(J&0x01) SPR_SET(15);
              }
            }
          }
        }
      }

      /* Update overlapping flag */
      OrThem>>=1;
    }

#undef SPR_SET
#undef SPR_OR
#undef SPR_SET16
}

// ----------------------------------------------------------------------
// Read a sprite-pattern byte from a Screen 8 VRAM address.
// ----------------------------------------------------------------------
static inline u8 Screen8SpriteByte(const u8 *base, int offset)
{
    u32 address = ((u32)(base - VDP_Memory) + offset) & 0x1FFFF;
    return VDP_Memory[VDP9938Screen8Address(address)];
}

// ----------------------------------------------------------------------
// Report whether any sprite is present on the requested Screen 8 line.
// ----------------------------------------------------------------------
u8 DoesScreen8LineHaveSprites(uint8_t Y)
{
    static const uint8_t SprHeights[4] = { 8,16,16,32 };
    uint8_t IH,OH;
    uint8_t *AT;
    int L,K;
    unsigned int M;

    if(SpritesOFF) return 0;

    OH = SprHeights[VDP[1]&0x03];
    IH = SprHeights[VDP[1]&0x02];
    AT = SprTab-4;
    M  = 0;

    for(L=0;L<32;++L)
    {
        M<<=1;AT+=4;
        K=Screen8SpriteByte(SprTab,AT-SprTab);
        if(K==216) break;
        K=(uint8_t)(K-VScroll);
        if(K>256-IH) K-=256;
        if((Y>K)&&(Y<=K+OH))
        {
            M|=1;
            break;
        }
    }

    return (M != 0);
}

// ----------------------------------------------------------------------
// Draw and color the sprites on one Screen 8 scanline.
// ----------------------------------------------------------------------
void ColorSpritesScreen8(uint8_t Y, u8 *ZBuf)
{
    static const uint8_t SprHeights[4] = { 8,16,16,32 };
    uint8_t C,IH,OH,J,OrThem;
    uint8_t *P,*PT,*AT,*O;
    int L,K;
    int spriteMinX = 256;
    int spriteMaxX = 0;
    unsigned int M;

    u8 CurrentEpoch = (++CurrentEpochSaved);

#define SPR_SET(n) do{ P[n]=C; O[n]=CurrentEpoch; }while(0)
#define SPR_OR(n)  do{ if(O[n]==CurrentEpoch) P[n]|=C; else { P[n]=C; O[n]=CurrentEpoch; } }while(0)
#define SPR_SET16(n) do{ *(u16 *)(P+n) = (u16)C | ((u16)C<<8); *(u16 *)(O+n) = (u16)CurrentEpoch | ((u16)CurrentEpoch<<8); }while(0)

    VDPStatus[0]&=~0x5F;
    if(SpritesOFF) return;

    OrThem = 0x00;
    OH = SprHeights[VDP[1]&0x03];
    IH = SprHeights[VDP[1]&0x02];
    AT = SprTab-4;
    C  = MAXSPRITE2+1;
    M  = 0;

    for(L=0;L<32;++L)
    {
        M<<=1;AT+=4;
        K=Screen8SpriteByte(SprTab,AT-SprTab);
        if(K==216) break;
        K=(uint8_t)(K-VScroll);
        if(K>256-IH) K-=256;
        if((Y>K)&&(Y<=K+OH))
        {
            if(!--C)
            {
                VDPStatus[0]|=0x40;
                if (!myConfig.maxSprites) break;
            }
            M|=1;
        }
    }

    VDPStatus[0]|=L<32? L:31;
    u8 zeroNotTransparent = (VDP[8]&0x20);

    for(;M;M>>=1,AT-=4)
        if(M&1)
        {
            K=(uint8_t)(Screen8SpriteByte(SprTab,AT-SprTab)-VScroll);
            if(K>256-IH) K-=256;
            J=Y-K-1;
            J = OH>IH? (J>>1):J;
            C=Screen8SpriteByte(SprTab,-0x0200+((AT-SprTab)<<2)+J);
            OrThem|=C&0x40;

            if((C&0x0F) || zeroNotTransparent)
            {
                PT = SprGen+((int)(IH>8? Screen8SpriteByte(SprTab,AT-SprTab+2)&0xFC:Screen8SpriteByte(SprTab,AT-SprTab+2))<<3)+J;
                int spriteX = Screen8SpriteByte(SprTab,AT-SprTab+1);
                if ((HAdjust & 1)) spriteX = (spriteX+1) & ~1;

                int visibleLeft = spriteX - ((C&0x80)? 32:0);
                int visibleRight = visibleLeft + OH;
                if (visibleLeft < spriteMinX) spriteMinX = visibleLeft;
                if (visibleRight > spriteMaxX) spriteMaxX = visibleRight;

                P=ZBuf+spriteX+(C&0x80? 0:32);
                O=OccBuf+spriteX+(C&0x80? 0:32);
                C&=0x0F;
                J=Screen8SpriteByte(SprGen,PT-SprGen);

                if(OrThem&0x20)
                {
                    if(OH>IH)
                    {
                        if (J)
                        {
                            if(J&0x80) { SPR_OR(0);SPR_OR(1); }
                            if(J&0x40) { SPR_OR(2);SPR_OR(3); }
                            if(J&0x20) { SPR_OR(4);SPR_OR(5); }
                            if(J&0x10) { SPR_OR(6);SPR_OR(7); }
                            if(J&0x08) { SPR_OR(8);SPR_OR(9); }
                            if(J&0x04) { SPR_OR(10);SPR_OR(11); }
                            if(J&0x02) { SPR_OR(12);SPR_OR(13); }
                            if(J&0x01) { SPR_OR(14);SPR_OR(15); }
                        }
                        if(IH>8)
                        {
                            J=Screen8SpriteByte(SprGen,PT-SprGen+16);
                            if (J)
                            {
                                if(J&0x80) { SPR_OR(16);SPR_OR(17); }
                                if(J&0x40) { SPR_OR(18);SPR_OR(19); }
                                if(J&0x20) { SPR_OR(20);SPR_OR(21); }
                                if(J&0x10) { SPR_OR(22);SPR_OR(23); }
                                if(J&0x08) { SPR_OR(24);SPR_OR(25); }
                                if(J&0x04) { SPR_OR(26);SPR_OR(27); }
                                if(J&0x02) { SPR_OR(28);SPR_OR(29); }
                                if(J&0x01) { SPR_OR(30);SPR_OR(31); }
                            }
                        }
                    }
                    else
                    {
                        if (J)
                        {
                            if(J&0x80) SPR_OR(0);
                            if(J&0x40) SPR_OR(1);
                            if(J&0x20) SPR_OR(2);
                            if(J&0x10) SPR_OR(3);
                            if(J&0x08) SPR_OR(4);
                            if(J&0x04) SPR_OR(5);
                            if(J&0x02) SPR_OR(6);
                            if(J&0x01) SPR_OR(7);
                        }
                        if(IH>8)
                        {
                            J=Screen8SpriteByte(SprGen,PT-SprGen+16);
                            if (J)
                            {
                                if(J&0x80) SPR_OR(8);
                                if(J&0x40) SPR_OR(9);
                                if(J&0x20) SPR_OR(10);
                                if(J&0x10) SPR_OR(11);
                                if(J&0x08) SPR_OR(12);
                                if(J&0x04) SPR_OR(13);
                                if(J&0x02) SPR_OR(14);
                                if(J&0x01) SPR_OR(15);
                            }
                        }
                    }
                }
                else
                {
                    if(OH>IH)
                    {
                        if (J)
                        {
                                if ((u32)P&1)
                                {
                                    if(J&0x80) { SPR_SET(0);SPR_SET(1); }
                                    if(J&0x40) { SPR_SET(2);SPR_SET(3); }
                                    if(J&0x20) { SPR_SET(4);SPR_SET(5); }
                                    if(J&0x10) { SPR_SET(6);SPR_SET(7); }
                                    if(J&0x08) { SPR_SET(8);SPR_SET(9); }
                                    if(J&0x04) { SPR_SET(10);SPR_SET(11); }
                                    if(J&0x02) { SPR_SET(12);SPR_SET(13); }
                                    if(J&0x01) { SPR_SET(14);SPR_SET(15); }
                                }
                                else
                                {
                                    if(J&0x80) { SPR_SET16(0); }
                                    if(J&0x40) { SPR_SET16(2); }
                                    if(J&0x20) { SPR_SET16(4); }
                                    if(J&0x10) { SPR_SET16(6); }
                                    if(J&0x08) { SPR_SET16(8); }
                                    if(J&0x04) { SPR_SET16(10); }
                                    if(J&0x02) { SPR_SET16(12); }
                                    if(J&0x01) { SPR_SET16(14); }
                                }
                        }
                        if(IH>8)
                        {
                            J=Screen8SpriteByte(SprGen,PT-SprGen+16);
                            if (J)
                            {
                                if ((u32)P&1)
                                {
                                    if(J&0x80) { SPR_SET(16);SPR_SET(17); }
                                    if(J&0x40) { SPR_SET(18);SPR_SET(19); }
                                    if(J&0x20) { SPR_SET(20);SPR_SET(21); }
                                    if(J&0x10) { SPR_SET(22);SPR_SET(23); }
                                    if(J&0x08) { SPR_SET(24);SPR_SET(25); }
                                    if(J&0x04) { SPR_SET(26);SPR_SET(27); }
                                    if(J&0x02) { SPR_SET(28);SPR_SET(29); }
                                    if(J&0x01) { SPR_SET(30);SPR_SET(31); }
                                }
                                else
                                {
                                    if(J&0x80) { SPR_SET16(16); }
                                    if(J&0x40) { SPR_SET16(18); }
                                    if(J&0x20) { SPR_SET16(20); }
                                    if(J&0x10) { SPR_SET16(22); }
                                    if(J&0x08) { SPR_SET16(24); }
                                    if(J&0x04) { SPR_SET16(26); }
                                    if(J&0x02) { SPR_SET16(28); }
                                    if(J&0x01) { SPR_SET16(30); }
                                }
                            }
                        }
                    }
                    else
                    {
                        if (J)
                        {
                            if(J&0x80) SPR_SET(0);
                            if(J&0x40) SPR_SET(1);
                            if(J&0x20) SPR_SET(2);
                            if(J&0x10) SPR_SET(3);
                            if(J&0x08) SPR_SET(4);
                            if(J&0x04) SPR_SET(5);
                            if(J&0x02) SPR_SET(6);
                            if(J&0x01) SPR_SET(7);
                        }
                        if(IH>8)
                        {
                            J=Screen8SpriteByte(SprGen,PT-SprGen+16);
                            if (J)
                            {
                                if(J&0x80) SPR_SET(8);
                                if(J&0x40) SPR_SET(9);
                                if(J&0x20) SPR_SET(10);
                                if(J&0x10) SPR_SET(11);
                                if(J&0x08) SPR_SET(12);
                                if(J&0x04) SPR_SET(13);
                                if(J&0x02) SPR_SET(14);
                                if(J&0x01) SPR_SET(15);
                            }
                        }
                    }
                }
            }

            OrThem>>=1;
        }

    if (Spr15Dst)
    {
        // 15-bit path: the YJK background is already RGB15 in Spr15Dst. Write sprite pixels straight in.
        for (int x = spriteMinX; x < spriteMaxX; x++)
        {
            int dx = x + Spr15Shift;     // sprites move with a horizontally adjusted background
            if (x >= 0 && x < 256 && dx >= 0 && dx < 256 && OccBuf[32 + x] == CurrentEpoch)
                Spr15Dst[dx] = XPal16[ZBuf[32 + x] & 0x0F];
        }
        Spr15MinX = (spriteMinX < 0)   ? 0   : spriteMinX;
        Spr15MaxX = (spriteMaxX > 256) ? 256 : spriteMaxX;
    }
    else
    {
    // Screen 8: fixed sprite colors. Screens 10/11/12: sprite colors come from the palette.
    const u8 *lut = (VDP[25] & 0x18) ? XPal : Screen8SpriteByteLUT;

    for (int x = spriteMinX; x < spriteMaxX; x++)
    {
        if (x >= 0 && x < 256 && OccBuf[32 + x] == CurrentEpoch)
            ZBuf[32 + x] = lut[ZBuf[32 + x]];
    }
    }
#undef SPR_SET
#undef SPR_OR
#undef SPR_SET16
}

// ----------------------------------------------------------------------
// Scan sprites for collision and status handling on a color-screen line.
// ----------------------------------------------------------------------
ITCM_CODE void ScanColorSprites(uint8_t Y)
{
  static const uint8_t SprHeights[4] = { 8,16,16,32 };
  uint8_t C,IH,OH;
  uint8_t *AT;
  int L,K;

  /* No extra sprites yet */
  VDPStatus[0]&=~0x5F;

  if(SpritesOFF) return;

  /* Assign initial values before counting */
  OH = SprHeights[VDP[1]&0x03];
  IH = SprHeights[VDP[1]&0x02];
  AT = SprTab-4;
  C  = MAXSPRITE2+1;

  u8 locVScroll = VScroll;
  /* Count displayed sprites */
  for(L=0;L<32;++L)
  {
    AT+=4;                    /* Iterating through SprTab      */
    K=AT[0];                  /* Read Y from SprTab            */
    if(K==216) break;         /* Iteration terminates if Y=216 */
    K=(uint8_t)(K-locVScroll);/* Sprite's actual Y coordinate  */
    if(K>256-IH) K-=256;      /* Y coordinate may be negative  */

    /* Mark all valid sprites with 1s, break at MAXSPRITE2 sprites */
    if((Y>K)&&(Y<=K+OH))
    {
      /* If we exceed the maximum number of sprites per line... */
      if(!--C)
      {
        /* Set 9thSprite flag in the VDP status register */
        VDPStatus[0]|=0x40;
        break;
      }
    }
  }

  /* Mark last checked sprite (9th in line, Y=216, or sprite #31) */
  VDPStatus[0]|=L<32? L:31;
}

// ----------------------------------------------------------------------
// Refresh a Screen 0 line, including sprites and the horizontal border.
// ----------------------------------------------------------------------
void RefreshLine0(u8 Y)
{
  register byte *T,K,Offset;
  register byte *P,FC,BC;
  u16 word1=0, word2=0, word3=0;

  DEBUG_REFRESH(0);

  P=XBuf[drawn_frame_number&1]+(Y<<8);
  BC = XPal[BGColor];
  FC = XPal[FGColor];

  if(!ScreenON)
    memset(P,XPal[BGColor],256);
  else
  {
    T=ChrTab+(Y>>3)*40;
    Offset=Y&0x07;

    u8 lastT = ~(*T);

    memset(P,XPal[BGColor], 8);  // Fill the first 8 pixels with background color since the screen in TEXT mode is 240 pixels and needs the border filled
    P += 8;                      // For this TEXT mode, we shift in 8 pixels to center the screen. We memset the background color to the first and last 8 pixels of a line to blank them.

    for(int X=0;X<40;X++)
    {
      if (lastT != *T) // Is this set of pixels different than the last one?
      {
          lastT=*T;
          K=ChrGen[((int)*T<<3)+Offset];
          P[0]=K&0x80? FC:BC;
          P[1]=K&0x40? FC:BC;
          P[2]=K&0x20? FC:BC;
          P[3]=K&0x10? FC:BC;
          P[4]=K&0x08? FC:BC;
          P[5]=K&0x04? FC:BC;
          // Save the data as we are likely to just repeat it...
          word1 = *((u16*)(P+0));
          word2 = *((u16*)(P+2));
          word3 = *((u16*)(P+4));
      }
      else // No change so we can just blast repeat the 6 bytes (16-bits at at time). This occurs frequently and saves us time.
      {
          u16 *destPtr = (u16*)P;
          *destPtr++ = word1;
          *destPtr++ = word2;
          *destPtr   = word3;
      }
      P+=6;T++;
    }

    memset(P, XPal[BGColor], 8);  // Fill the last 8 pixels with background color since the screen in TEXT mode is 240 pixels and needs the border filled
  }
}


// ----------------------------------------------------------------------
// Refresh a Screen 1 line, including sprites.
// ----------------------------------------------------------------------
void RefreshLine1(u8 uY)
{
  register byte K=0,Offset,FC,BC;
  register u8 *T;
  register u32 *P;
  u8 lastT;

  DEBUG_REFRESH(1);

  P=(u32*) (XBuf[drawn_frame_number&1]+(uY<<8));
  u32 ptLow = 0;
  u32 ptHigh = 0;

  if(!ScreenON)
    memset(P,XPal[BGColor],256);
  else
  {
    T=ChrTab+((int)(uY&0xF8)<<2);
    Offset=uY&0x07;

    lastT = ~(*T);

    for(int X=0;X<32;X++)
    {
      if (lastT != *T)
      {
          lastT=*T;

          BC=ColTab[lastT>>3];
          K=ChrGen[((int)lastT<<3)+Offset];

          FC=BC>>4;
          BC=BC&0x0F;

          /*
           * Expand the actual DS palette values into four
           * identical bytes, then use the 4-bit character
           * pattern as a byte-selection mask.
           */
          u32 fgWord = XPal[FC];
          u32 bgWord = XPal[BC];

          fgWord |= fgWord << 8;
          fgWord |= fgWord << 16;

          bgWord |= bgWord << 8;
          bgWord |= bgWord << 16;

          u32 diff = fgWord ^ bgWord;

          ptLow  = bgWord ^ (diff & Screen2NibbleMask[K >> 4]);
          ptHigh = bgWord ^ (diff & Screen2NibbleMask[K & 0x0F]);
      }

      *P++ = ptLow;
      *P++ = ptHigh;
      T++;
    }

    RefreshSprites(uY);
  }
}


// ----------------------------------------------------------------------
// Refresh a Screen 2 line, including sprites.
// ----------------------------------------------------------------------
ITCM_CODE void RefreshLine2(u8 uY)
{
  u32 *P;
  register byte FC,BC;
  register byte K,*T;
  u16 J;

  DEBUG_REFRESH(2);

  int dstY = (int)uY + VAdjust;
  if ((dstY < 0) || (dstY >= 192))
    return;

  P=(u32*)(XBuf[drawn_frame_number&1]+(dstY<<8));

  if (!ScreenON)
  {
    memset(XBuf[drawn_frame_number&1] + (dstY<<8), XPal[BGColor], 256);
  }
  else
  {
    u32 ptLow = 0;
    u32 ptHigh = 0;

    u8 srcY = uY + VScroll;

    J = ((u16)((u16)srcY&0xC0)<<5) + (srcY&0x07);
    T = ChrTab + ((u16)((u16)srcY&0xF8)<<2);

    u8 lastT = ~(*T);

    for(int X=0;X<32;X++)
    {
      u8 newT = *T;

      if (lastT != newT)
      {
          lastT = newT;

          u16 addr = J + ((u16)lastT << 3);

          K  = ColTab[addr & ColTabM];

          FC = K >> 4;
          BC = K & 0x0F;

          K = ChrGen[addr & ChrGenM];

          /*
           * XPal[] contains the actual DS palette indices.
           * Expand each to four identical pixel bytes.
           */
          u32 fg = XPal[FC];
          u32 bg = XPal[BC];

          fg |= fg << 8;
          fg |= fg << 16;

          bg |= bg << 8;
          bg |= bg << 16;

          u32 diff = fg ^ bg;

          ptLow =
              bg ^ (diff & Screen2NibbleMask[K >> 4]);

          ptHigh =
              bg ^ (diff & Screen2NibbleMask[K & 0x0F]);
      }

      *P++ = ptLow;
      *P++ = ptHigh;
      T++;
    }

    RefreshSprites(uY);
  }
}

// ----------------------------------------------------------------------
// Refresh a Screen 3 line, including sprites.
// ----------------------------------------------------------------------
void RefreshLine3(u8 uY)
{
  byte X,K,Offset;
  byte *P,*T;
  u8 lastT;

  DEBUG_REFRESH(3);

  P=XBuf[drawn_frame_number&1]+(uY<<8);

  if (!ScreenON)
  {
    memset(XBuf[drawn_frame_number&1] + (uY<<8), XPal[BGColor], 256);
  }
  else
  {
    u8 ptLow = 0; u8 ptHigh = 0;
    T=ChrTab+((int)(uY&0xF8)<<2);
    lastT = ~(*T);
    Offset=(uY&0x1C)>>2;
    u32 dword1=0, dword2=0;
    for(X=0;X<32;X++)
    {
      if (lastT != *T)
      {
          lastT = *T;
          K=ChrGen[((int)lastT<<3)+Offset];
          ptLow  = XPal[K>>4];
          ptHigh = XPal[K&0x0F];
          P[0]=P[1]=P[2]=P[3]=ptLow;
          P[4]=P[5]=P[6]=P[7]=ptHigh;
          dword1 = *((u32*)(P+0));
          dword2 = *((u32*)(P+4));
      }
      else
      {
          u32 *destPtr = (u32*)P;
          *destPtr++ = dword1;
          *destPtr   = dword2;
      }
      P+=8;T++;
    }
    RefreshSprites(uY);
  }
}

// -----------------------------------------------------------------------------------------------------------
// We render the line into a fast (DTCM) buffer and then copy out wholesale to the LCD.
// The LS_BASE of 64 here provides generous margin both sides for HAdjust (~±8) + sprite draw overshoot (±32)
// -----------------------------------------------------------------------------------------------------------
#define LS_BASE 64
static u8 LineScratch[400] ALIGN(32) __attribute__((section(".dtcm")));

// ----------------------------------------------------------------------
// Prepare the scratch border pixels used by the horizontal scroll.
// ----------------------------------------------------------------------
ITCM_CODE uint8_t *RefreshBorder(uint8_t Y)
{
    int shift = HAdjust & ~1;   // even-only clamp - we only scroll in 2 pixel jumps which is not perfect but allows for faster rendering.

    if (ScrMode == 6)
    {
        // Screen 6's border splits into two independent 2-bit fields
        u8 borderEven = (BGColor>>2)&0x03;   // BD3-BD2
        u8 borderOdd  = BGColor&0x03;        // BD1-BD0
        if (shift > 0)      for (int i=0;i<shift;i++)  LineScratch[LS_BASE+i] = (i&1) ? borderOdd:borderEven;
        else if (shift < 0) for (int i=0;i<-shift;i++)  LineScratch[LS_BASE+256+shift+i] = (i&1) ? borderOdd:borderEven;
    }
    else
    {
        if (shift > 0)      memset(LineScratch+LS_BASE, BGColor, shift);
        else if (shift < 0) memset(LineScratch+LS_BASE+256+shift, BGColor, -shift);
    }

    return LineScratch + LS_BASE + shift;
}

// ----------------------------------------------------------------------
// Copy one prepared scanline into the active display buffer.
// ----------------------------------------------------------------------
#define PACK4_WORD(s) ( \
    (u32)XPal[(u8)(s)]                 | \
    ((u32)XPal[(u8)((s) >> 8)]  << 8)  | \
    ((u32)XPal[(u8)((s) >> 16)] << 16) | \
    ((u32)XPal[(u8)((s) >> 24)] << 24))

ITCM_CODE void CommitLine(u8 Y)
{
    u32 * restrict dst =
        (u32 *)(XBuf[drawn_frame_number & 1] + ((u16)Y << 8));

    const u32 * restrict src =
        (const u32 *)(LineScratch + LS_BASE);

    // -------------------------------------------------------------
    // Do NOT touch this unless you know exactly what you're doing.
    // When I run the loop at 1x (64 iterations), it produces code
    // that is almost 10% slower than 2x. And when I run the loop
    // at 4x (16 iterations), it produces code that is almost 8%
    // slower than 2x. The 2x code generates a 64-bit LDRD and STRD
    // instructions which REALLY pushes throughput to the max.
    // -------------------------------------------------------------
    for (int i = 0; i < 32; i++)
    {
        u32 s = *src++;
        *dst++ = PACK4_WORD(s);

        s = *src++;
        *dst++ = PACK4_WORD(s);
    }
}

#undef PACK4_WORD

// ---------------------------------------------------------------------------------
// V9958 horizontal scroll (R#26/R#27) + left mask (R#25 MSK) for Screens 4 and 5.
//
// Design: only the BACKGROUND source is scrolled. P (the line pointer returned
// by RefreshBorder) is never moved, so ColorSprites(Y, P-32) and CommitLine()
// are unchanged and sprites stay put exactly as on real hardware.
// Scrolling is quantised to 2 pixels, matching the HAdjust handling.
// SP2 (two-page wrap) is not handled; wrap is 256 pixels.
// ---------------------------------------------------------------------------------
static u8 ScrollRow[128] ALIGN(4) __attribute__((section(".dtcm")));   // Screen 5: rotated source row
static u8 NameRow[36]    ALIGN(4) __attribute__((section(".dtcm")));   // Screen 4: rotated name table row

// ---------------------------------------------------------------
// R#25 bit 1 (MSK): leftmost 8 pixels show the backdrop color.
// Called after sprites so the sprites are masked too.
// ---------------------------------------------------------------
static __attribute__((noinline)) void ApplyLeftMask(void)
{
    // -----------------------------------------------------------------------------------------------------------
    // The V9958 chip has a bit to tell us if we should mask pixels. However, since the DS doesn't really have
    // a border to show, if the HAdjust is negative, we will crop half as many pixels. Not exact but good enough.
    // -----------------------------------------------------------------------------------------------------------
    if (VDP[25] & 0x02)
    {
        u32 c = 0x10101010; // Index 16 is our 'almost black'. Should be border color but on DS we don't have a border.
        u32 *p32 = (u32*)(LineScratch + LS_BASE);
        p32[0] = c;

        // If HAdjust is negative, we've already cropped some pixels off the screen...
        // This keeps some games from having their score area pixel-eroded.
        if (HAdjust > -2)
        {
            p32[1] = c;
        }
        p32[1] = c;
    }

    // --------------------------------------------------
    // Did user specifically ask to mask L or R borders?
    // --------------------------------------------------
    if (myConfig.borderMask & 0x03)
    {
        u32 *src32 = (u32*)(LineScratch + LS_BASE);

        // We mask with index color 16 which is as close as we can get to black in the fixed part of the palette.
        if (myConfig.borderMask & 1)
        {
            // Mask Left side
            src32[0] = 0x10101010;
            src32[1] = 0x10101010;
        }

        if (myConfig.borderMask & 2)
        {
            // Mask Right side
            src32[62] = 0x10101010;
            src32[63] = 0x10101010;
        }
    }
}

// ---------------------------------------------------------------------
// 9-bit scroll position (0..511): background pixel shown at screen X=0
// ---------------------------------------------------------------------
static inline __attribute__((always_inline)) int HScrollRaw(void)
{
    return (((VDP[26] & 0x3F) << 3) - (VDP[27] & 7)) & 511;
}

// ---------------------------------------------------------------------
// Special version of the above for Screen 4 - quantization to 2 pixels.
// ---------------------------------------------------------------------
static inline __attribute__((always_inline)) int HScrollStart(void)   // used by Screen 4
{
    return HScrollRaw() & 0xFE;
}

// ---------------------------------------------------------------------
// This handles the V9958 horizontal scroll register magic for Screen 4
// ---------------------------------------------------------------------
ITCM_CODE u8 *HandlePageScrollScreen4(u8 *T, u8 *P, uint8_t **Pbg, int *tiles, int *start)
{
    int page = 0;

    if (VDP[25] & 1)
    {
        // Separate the initial page from the offset within it.
        page = (VDP[26] & 0x20) != 0;

        int scroll = ((VDP[26] & 0x1F) << 3) - (VDP[27] & 7);

        // R27 subtraction can borrow across the page boundary.
        if (scroll < 0)
        {
            scroll += 256;
            page ^= 1;
        }

        *start = scroll & 254;

        // In SP2 mode, R26 bit 5 selects the page.
        // Preserve the row address but replace its page bit.
        uint32_t rowOffset = (uint32_t)(T - VDP_Memory);
        rowOffset &= ~0x8000u;

        if (page)
            rowOffset ^= 0x8000u;

        T = VDP_Memory + rowOffset;

        if (*start)
        {
            int col = *start >> 3;
            *Pbg = P - (*start & 7);

            // Read across the page boundary when necessary.
            for (int i = 0; i < 34; i++)
            {
                int c = col + i;
                uint32_t addr = rowOffset + (c & 31);

                if (c >= 32)
                    addr ^= 0x8000u;

                NameRow[i] = VDP_Memory[addr];
            }

            T = NameRow;
            *tiles = 34;
        }
    }
    else
    {
        *start = HScrollStart();

        if (*start)
        {
            int col = *start >> 3;
            *Pbg = P - (*start & 7);

            for (int i = 0; i < 34; i++)
            {
                NameRow[i] = T[(col + i) & 31];
            }

            T = NameRow;
            *tiles = 34;
        }
    }

    return T;
}

// ------------------------------------------------------------------------------------
// Decode one Screen 4 (Graphic 3) tile row into two 32-bit words (p0 = left 4 pixels,
// p1 = right 4) with a one-entry cache so runs of identical tiles are free.
// ------------------------------------------------------------------------------------
// ------------------------------------------------------------------------------------
// Decode one Screen 4 (Graphic 3) tile row into two 32-bit words (p0 = left 4 pixels,
// p1 = right 4) with a one-entry cache so runs of identical tiles are free.
// ------------------------------------------------------------------------------------
#define S4_DECODE(tv)                                                          \
    if ((uint32_t)(tv) != lastT)                                               \
    {                                                                          \
        lastT = (uint32_t)(tv);                                                \
        uint32_t idx   = (uint32_t)(I + ((int)(tv) << 3));                     \
        uint32_t K_col = col[idx & colMask];                                   \
        uint32_t Kb    = chr[idx & chrMask];                                   \
        uint32_t fg = K_col >> 4;                                              \
        uint32_t bg = K_col & 0x0F;                                            \
        fg |= fg << 8;  fg |= fg << 16;                                        \
        bg |= bg << 8;  bg |= bg << 16;                                        \
        uint32_t diff = fg ^ bg;                                               \
        p0 = bg ^ (diff & Screen2NibbleMask[Kb >> 4]);                         \
        p1 = bg ^ (diff & Screen2NibbleMask[Kb & 0x0F]);                       \
    }

// ----------------------------------------------------------------------
// Refresh one scanline of Screen 4, including sprites. Screen 4 is not
// as common as Screen 5 but many fast-action horizontal shooters use it.
// ----------------------------------------------------------------------
ITCM_CODE void RefreshLine4(uint8_t Y)
{
    DEBUG_REFRESH(4);

    if (!ScreenON)
    {
        memset(XBuf[drawn_frame_number&1] + (Y<<8), XPal[BGColor], 256);
    }
    else
    {
        typedef uint16_t may_alias_u16 __attribute__((__may_alias__));
        uint8_t *T;
        int I;

        uint8_t *P = RefreshBorder(Y);

        uint32_t srcY = Y + VScroll;

        T = ChrTab + ((int)(srcY & 0xF8) << 2);
        I = ((int)(srcY & 0xC0) << 5) + (srcY & 0x07);

        // Very slightly faster to point to the tables and let GCC know nothing is going to change
        const uint8_t * restrict col = ColTab;
        const uint8_t * restrict chr = ChrGen;
        const uint32_t colMask = ColTabM;
        const uint32_t chrMask = ChrGenM;

        // ---- Horizontal Scroll handling of V9958
        uint8_t *Pbg = P;
        int tiles = 32;
        int start = 0;

        T = HandlePageScrollScreen4(T, P, &Pbg, &tiles, &start);

        int misaligned = ((uintptr_t)Pbg & 3) != 0;

        typedef uint32_t may_alias_u32 __attribute__((__may_alias__));

        may_alias_u32 *P32;
        may_alias_u16 *P16;

        if (!misaligned)
            P32 = (may_alias_u32 *)__builtin_assume_aligned(Pbg, 4);
        else
            P16 = (may_alias_u16 *)Pbg;

        uint32_t lastT = 0xFFFFFFFF;
        uint32_t p0 = 0;
        uint32_t p1 = 0;

        if (!misaligned)
        {
            int X = tiles >> 1;
            do
            {
                uint16_t chars = *(const may_alias_u16 *)T;
                T += sizeof(chars);

                uint32_t t_val = chars & 0xFF;
                S4_DECODE(t_val);
                P32[0] = p0;
                P32[1] = p1;

                t_val = (chars >> 8) & 0xFF;
                S4_DECODE(t_val);
                P32[2] = p0;
                P32[3] = p1;

                P32 += 4;
            } while (--X);
        }
        else
        {
            // Unaligned output (odd HAdjust/scroll combinations): 16-bit stores
            int X = tiles;
            do
            {
                uint32_t t_val = *T++;
                S4_DECODE(t_val);
                P16[0] = (uint16_t)p0;
                P16[1] = (uint16_t)(p0 >> 16);
                P16[2] = (uint16_t)p1;
                P16[3] = (uint16_t)(p1 >> 16);
                P16 += 4;
            } while (--X);
        }

        // The scrolled background overshoots P by up to 6 pixels on the left and ~8 on the right.
        // If a horizontal border adjust is active, repaint the border pixels it clobbered.
        if (start && (HAdjust & ~1)) RefreshBorder(Y);

        ColorSprites(Y, P-32);

        ApplyLeftMask();

        CommitLine(Y);
    }
}

// ---------------------------------------------------------------------
// This handles the V9958 horizontal scroll register magic for Screen 5
// ---------------------------------------------------------------------
ITCM_CODE const u8 *HandlePageScrollScreen5(const u8 *src)
{
    if (VDP[25] & 1)
    {
        // R26 bit 5 selects the initial page.
        int page = (VDP[26] & 0x20) != 0;

        // Calculate the offset within the selected 256-pixel page.
        int scroll = ((VDP[26] & 0x1F) << 3) - (VDP[27] & 7);

        // Fine-scroll subtraction can borrow from the page bit.
        if (scroll < 0)
        {
            scroll += 256;
            page ^= 1;
        }

        // Screen 5 stores two pixels per byte.
        int off = (scroll & 254) >> 1;

        // In SP2 mode, R2 bit 5 must not determine the display page.
        // Preserve the upper VRAM bank and the row address.
        u32 rowOffset = (u32)(src - VDP_Memory) & ~0x8000;

        if (page)
            rowOffset ^= 0x8000;

        const u8 *a = VDP_Memory + rowOffset;
        const u8 *b = VDP_Memory + (rowOffset ^ 0x8000);

        // Draw from the selected page, then wrap to the other page.
        memcpy(ScrollRow, a + off, 128 - off);
        memcpy(ScrollRow + 128 - off, b, off);

        src = ScrollRow;
    }
    else
    {
        int start = HScrollStart();

        if (start)
        {
            int off = start >> 1;

            memcpy(ScrollRow, src + off, 128 - off);
            memcpy(ScrollRow + 128 - off, src, off);

            src = ScrollRow;
        }
    }

    return src;
}

// ---------------------------------------------------------------------
// Returns 1 if any sprite is on line Y (caller must then run ColorSprites).
// If there is none, this does exactly what ColorSprites would have done to
// VDPStatus[0] on an empty line, so skipping ColorSprites changes nothing.
// Same Y math and loop as ColorSprites(). Not in ITCM on purpose.
// ---------------------------------------------------------------------
ITCM_CODE static __attribute__((noinline)) int Screen5LineHasSprites(uint8_t Y)
{
    static const uint8_t SprHeights[4] = { 8,16,16,32 };

    VDPStatus[0] &= ~0x5F;
    if (SpritesOFF) return 0;

    const uint8_t OH = SprHeights[VDP[1]&0x03];
    const uint8_t IH = SprHeights[VDP[1]&0x02];
    const uint8_t *AT = SprTab;
    int L;

    for (L = 0; L < 32; ++L, AT += 4)
    {
        int K = AT[0];
        if (K == 216) break;
        K = (uint8_t)(K - VScroll);
        if (K > 256 - IH) K -= 256;
        if ((Y > K) && (Y <= K + OH)) return 1;     // sprite here: ColorSprites takes over
    }

    VDPStatus[0] |= (L < 32) ? L : 31;
    return 0;
}

// ------------------------------------------------------------------------
// Refresh one scanline of Screen 5, including sprites. By far, Screen 5
// is the most popular screen mode for the MSX2/2+ and so we go out of
// our way to try and optimize this so we can keep up at the 60fps target.
// ------------------------------------------------------------------------
ITCM_CODE void RefreshLine5(u8 uY)
{
    DEBUG_REFRESH(5);

    if (!ScreenON)
    {
      memset(XBuf[drawn_frame_number&1] + (uY<<8), XPal[BGColor], 256);
    }
    else
    {
        // Direct path: nothing shifts the line, nothing masks it, no sprites on it.
        // (Screen5LineHasSprites is only called when the cheap tests pass, so on
        // every other line ColorSprites keeps doing the status update itself.)
        int direct = 0;
        if (!(HAdjust & ~1) && !(VDP[25] & 0x02) && !(myConfig.borderMask & 0x03))
            direct = !Screen5LineHasSprites(uY);

        uint8_t *P;
        const u16 *lut = nibbleLUT16;

        if (direct)
        {
            lut = nibbleLUTPal;
            P = XBuf[drawn_frame_number&1] + ((u32)uY << 8);
        }
        else
        {
            P = RefreshBorder(uY);
        }

        const u8 *src = ChrTab + (((u32)(uY + VScroll) << 7) & ChrTabM & 0x7FFF);

        if (FlipEvenOdd && OddPage && VDP_Memory <= src - 0x8000)
            src -= 0x8000;

        // -------------------------------------------------------------
        // V9958 horizontal scrolling... both single page and dual page.
        // -------------------------------------------------------------
        src = HandlePageScrollScreen5(src);

        // Alignment is CONSTANT for the whole scanline (RefreshBorder's shift
        // doesn't change mid-line), so check it once rather than per-pixel.
        // (A direct line is always aligned: XBuf rows are 256 bytes.)
        int misaligned = ((uintptr_t)P & 3) != 0;

        if (!misaligned)
        {
            u32 * restrict dst32 = (u32*)P;
            const u32 * restrict src32 = (const u32*)src;

            for (int i = 0; i < 16; i++)
            {
                u32 s0 = src32[0];
                u32 s1 = src32[1];

                u32 a0 = lut[s0 & 255];
                u32 a1 = lut[(s0 >> 8) & 255];
                u32 a2 = lut[(s0 >> 16) & 255];
                u32 a3 = lut[s0 >> 24];

                u32 b0 = lut[s1 & 255];
                u32 b1 = lut[(s1 >> 8) & 255];
                u32 b2 = lut[(s1 >> 16) & 255];
                u32 b3 = lut[s1 >> 24];

                dst32[0] = a0 | (a1 << 16);
                dst32[1] = a2 | (a3 << 16);
                dst32[2] = b0 | (b1 << 16);
                dst32[3] = b2 | (b3 << 16);

                src32 += 2;
                dst32 += 4;
            }
        }
        else
        {
            // ------------------------------------------------------
            // Never a direct line, so this always uses the raw LUT.
            // ------------------------------------------------------
            u16 *dst16 = (u16*)P;

            for (int i = 0; i < 128; i += 8)
            {
                u32 s0 = *(const u32*)(src + i);
                u32 s1 = *(const u32*)(src + i + 4);

                u32 r0 = nibbleLUT16[s0 & 0xFF]         | (nibbleLUT16[(s0 >> 8)  & 0xFF] << 16);
                u32 r1 = nibbleLUT16[(s0 >> 16) & 0xFF] | (nibbleLUT16[(s0 >> 24) & 0xFF] << 16);
                u32 r2 = nibbleLUT16[s1 & 0xFF]         | (nibbleLUT16[(s1 >> 8)  & 0xFF] << 16);
                u32 r3 = nibbleLUT16[(s1 >> 16) & 0xFF] | (nibbleLUT16[(s1 >> 24) & 0xFF] << 16);

                dst16[0]=(u16)r0; dst16[1]=(u16)(r0>>16);
                dst16[2]=(u16)r1; dst16[3]=(u16)(r1>>16);
                dst16[4]=(u16)r2; dst16[5]=(u16)(r2>>16);
                dst16[6]=(u16)r3; dst16[7]=(u16)(r3>>16);
                dst16 += 8;
            }
        }

        if (!direct)
        {
            // P was never moved by the scroll, so sprites land where they always did.
            ColorSprites(uY, P-32);

            // Apply any masking if needed
            ApplyLeftMask();

            // And commit the line (if not already directly rendered)
            CommitLine(uY);
        }
    }
}

// ----------------------------------------------------------------------
// Handle page scrolling for a Screen 6 source row. Left out of ITCM as
// we don't have any fast memory left and Screen 6 is generally only used
// for the BIOS title screen and very little else.
// ----------------------------------------------------------------------
const u8 *HandlePageScrollScreen6(const u8 *src)
{
    u32 tmp[32];  // 128 bytes on the (DTCM) stack, word-aligned
    int scroll;
    const u8 *a, *b;

    // Fast path: no horizontal scroll (the common case, e.g. BIOS splash when not moving).
    if (!((VDP[26] & 0x1F) | (VDP[27] & 7)))
    {
        // Single page mode: the row is the source row as-is.
        if (!(VDP[25] & 1))
            return src;

        // Two-page mode: the page comes from R26 bit 5, not from 'src'.
        u32 rowOffset = (u32)(src - VDP_Memory) & ~0x8000;
        if (VDP[26] & 0x20)
            rowOffset |= 0x8000;

        return VDP_Memory + rowOffset;
    }
    
    // Slow path: horizontal scroll and copy out to ScrollRow[]
    if (VDP[25] & 1)
    {
        int page = (VDP[26] & 0x20) != 0;

        scroll = ((VDP[26] & 0x1F) << 4) - ((VDP[27] & 7) << 1);
        if (scroll < 0)
        {
            scroll += 512;
            page ^= 1;
        }

        u32 rowOffset = (u32)(src - VDP_Memory) & ~0x8000;
        if (page)
            rowOffset ^= 0x8000;

        a = VDP_Memory + rowOffset;
        b = VDP_Memory + (rowOffset ^ 0x8000);
    }
    else
    {
        scroll = (((VDP[26] & 0x1F) << 4) - ((VDP[27] & 7) << 1)) & 511;
        a = b = src;
    }

    const int start = scroll >> 2;      // 0..127, first byte in page 'a'
    const int n1    = 128 - start;      // bytes available from 'a'
    u8 *dst = (u8 *)tmp;

    if (!(scroll & 2))
    {
        // Both pixels come from the same byte: bits 7:6 and 3:2.
        const u8 *p = a + start;
        for (int i = 0; i < n1; i++)
            *dst++ = *p++ & 0xCC;

        p = b;
        for (int i = n1; i < 128; i++)
            *dst++ = *p++ & 0xCC;
    }
    else
    {
        // pixel0 = bits 3:2 of byte j, pixel1 = bits 7:6 of byte j+1.
        const u8 *p = a + start;
        u32 c0 = *p++;
        for (int i = 0; i < n1 - 1; i++)
        {
            u32 c1 = *p++;
            *dst++ = (u8)(((c0 << 4) & 0xC0) | ((c1 >> 4) & 0x0C));
            c0 = c1;
        }

        // Boundary: last byte of 'a', then 'b'.
        p = b;
        for (int i = n1 - 1; i < 128; i++)
        {
            u32 c1 = *p++;
            *dst++ = (u8)(((c0 << 4) & 0xC0) | ((c1 >> 4) & 0x0C));
            c0 = c1;
        }
    }

    // 32-bit copy out (ScrollRow must be 4-byte aligned).
    u32 *d = (u32 *)ScrollRow;
    for (int i = 0; i < 32; i++)
    {
        d[i] = tmp[i];
    }

    return ScrollRow;
}

// -----------------------------------------------------------------------
// Refresh a Screen 6 line: 512x192 pixels with 4 bitmap colors. 
// Generally only used for the BIOS title screen and very little else.
// -----------------------------------------------------------------------
ITCM_CODE void RefreshLine6(u8 uY)
{
    DEBUG_REFRESH(6);

    if (!ScreenON)
    {
        memset(XBuf[drawn_frame_number&1] + (uY<<8), XPal[BGColor], 256);
    }
    else
    {
        uint8_t *P = RefreshBorder(uY);

        u32 * restrict dst32 = (u32*)P;

        const u8 *src = ChrTab +
            (((u32)(uY + VScroll) << 7) & ChrTabM & 0x7FFF);

        // -------------------------------------------------------------
        // V9958 horizontal scrolling might be needed...
        // -------------------------------------------------------------
        src = HandlePageScrollScreen6(src);

        // -------------------------------------------------------------
        // Screen 6 conversion to the video output buffer...
        // -------------------------------------------------------------
        for (int i = 0; i < 128; i += 2)
        {
            u32 b0 = src[i];
            u32 b1 = src[i+1];

            *dst32++ =
                ((b0 >> 6) & 3) |
                (((b0 >> 2) & 3) << 8) |
                (((b1 >> 6) & 3) << 16) |
                (((b1 >> 2) & 3) << 24);
        }

        ColorSprites(uY, P-32);
        CommitLine(uY);
    }
}

// -------------------------------------------------------------------------
// Render Screen 7 sprites in zoom mode, clipping them to the viewport.
// Zooming is only done by the user when they need to more closely read/
// inspect the text on screen and so doesn't have to be in fast ITCM memory.
// -------------------------------------------------------------------------
void ColorSprites_Zoomed(uint8_t Y, u8 *ZBuf)
{
    static const uint8_t SprHeights[4] = { 8,16,16,32 };
    uint8_t C,IH,OH,J,OrThem;
    uint8_t *P,*PT,*AT,*O;
    int L,K;
    int spriteX;
    unsigned int M;

    u8 CurrentEpoch = ++CurrentEpochSaved;

    /*
     * Map a normal sprite pixel n to two zoom output pixels.
     * spriteX is the doubled sprite origin minus the viewport pan.
     * The unsigned bounds checks reject negative coordinates too.
     */
#define SPR_SET(n) do {                                     \
    int _x = spriteX + ((n) << 1);                          \
    if ((unsigned)_x < 255u) {                              \
        P[_x] = C; P[_x+1] = C;                             \
        O[_x] = CurrentEpoch; O[_x+1] = CurrentEpoch;       \
    }                                                       \
} while (0)

#define SPR_OR(n) do {                                      \
    int _x = spriteX + ((n) << 1);                          \
    if ((unsigned)_x < 255u) {                              \
        if (O[_x] == CurrentEpoch) P[_x] |= C;              \
        else { P[_x] = C; O[_x] = CurrentEpoch; }           \
        if (O[_x+1] == CurrentEpoch) P[_x+1] |= C;          \
        else { P[_x+1] = C; O[_x+1] = CurrentEpoch; }       \
    }                                                       \
} while (0)

    VDPStatus[0] &= ~0x5F;

    if (SpritesOFF)
        return;

    OrThem = 0;
    OH = SprHeights[VDP[1] & 0x03];
    IH = SprHeights[VDP[1] & 0x02];
    AT = SprTab - 4;
    C = MAXSPRITE2 + 1;
    M = 0;

    /* Count displayed sprites, retaining the normal sprite limit. */
    for (L = 0; L < 32; ++L)
    {
        M <<= 1;
        AT += 4;

        K = AT[0];
        if (K == 216)
            break;

        K = (uint8_t)(K - VScroll);
        if (K > 256 - IH)
            K -= 256;

        if ((Y > K) && (Y <= K + OH))
        {
            if (!--C)
            {
                VDPStatus[0] |= 0x40;
                if (!myConfig.maxSprites)
                    break;
            }

            M |= 1;
        }
    }

    VDPStatus[0] |= L < 32 ? L : 31;

    u8 zeroNotTransparent = (VDP[8] & 0x20);

    /* Draw the selected sprites in the same order as ColorSprites(). */
    for (; M; M >>= 1, AT -= 4)
    {
        if (!(M & 1))
            continue;

        K = (uint8_t)(AT[0] - VScroll);
        if (K > 256 - IH)
            K -= 256;

        J = Y - K - 1;
        J = OH > IH ? (J >> 1) : J;

        C = SprTab[-0x0200 + ((AT - SprTab) << 2) + J];
        OrThem |= C & 0x40;

        if ((C & 0x0F) || zeroNotTransparent)
        {
            PT = SprGen +
                 ((int)(IH > 8 ? AT[2] & 0xFC : AT[2]) << 3) + J;

            /*
             * In the normal renderer, the padded ZBuf origin and the
             * early-clock bit together determine the sprite's screen X.
             * Convert that coordinate to the zoomed source coordinate.
             */
            spriteX = ((int)AT[1] - ((C & 0x80) ? 32 : 0)) * 2 - (int)screenPanX + 32;

            P = ZBuf;
            O = OccBuf;

            C &= 0x0F;
            J = PT[0];

            if (OrThem & 0x20)
            {
                /* Overlapping sprites: preserve the original OR rules. */
                if (OH > IH)
                {
                    if (J)
                    {
                        if (J & 0x80) { SPR_OR(0);  SPR_OR(1);  }
                        if (J & 0x40) { SPR_OR(2);  SPR_OR(3);  }
                        if (J & 0x20) { SPR_OR(4);  SPR_OR(5);  }
                        if (J & 0x10) { SPR_OR(6);  SPR_OR(7);  }
                        if (J & 0x08) { SPR_OR(8);  SPR_OR(9);  }
                        if (J & 0x04) { SPR_OR(10); SPR_OR(11); }
                        if (J & 0x02) { SPR_OR(12); SPR_OR(13); }
                        if (J & 0x01) { SPR_OR(14); SPR_OR(15); }
                    }

                    if (IH > 8)
                    {
                        J = PT[16];
                        if (J)
                        {
                            if (J & 0x80) { SPR_OR(16); SPR_OR(17); }
                            if (J & 0x40) { SPR_OR(18); SPR_OR(19); }
                            if (J & 0x20) { SPR_OR(20); SPR_OR(21); }
                            if (J & 0x10) { SPR_OR(22); SPR_OR(23); }
                            if (J & 0x08) { SPR_OR(24); SPR_OR(25); }
                            if (J & 0x04) { SPR_OR(26); SPR_OR(27); }
                            if (J & 0x02) { SPR_OR(28); SPR_OR(29); }
                            if (J & 0x01) { SPR_OR(30); SPR_OR(31); }
                        }
                    }
                }
                else
                {
                    if (J)
                    {
                        if (J & 0x80) SPR_OR(0);
                        if (J & 0x40) SPR_OR(1);
                        if (J & 0x20) SPR_OR(2);
                        if (J & 0x10) SPR_OR(3);
                        if (J & 0x08) SPR_OR(4);
                        if (J & 0x04) SPR_OR(5);
                        if (J & 0x02) SPR_OR(6);
                        if (J & 0x01) SPR_OR(7);
                    }

                    if (IH > 8)
                    {
                        J = PT[16];
                        if (J)
                        {
                            if (J & 0x80) SPR_OR(8);
                            if (J & 0x40) SPR_OR(9);
                            if (J & 0x20) SPR_OR(10);
                            if (J & 0x10) SPR_OR(11);
                            if (J & 0x08) SPR_OR(12);
                            if (J & 0x04) SPR_OR(13);
                            if (J & 0x02) SPR_OR(14);
                            if (J & 0x01) SPR_OR(15);
                        }
                    }
                }
            }
            else
            {
                /* Non-overlapping sprites: retain original pattern logic. */
                if (OH > IH)
                {
                    if (J)
                    {
                        if (J & 0x80) { SPR_SET(0);  SPR_SET(1);  }
                        if (J & 0x40) { SPR_SET(2);  SPR_SET(3);  }
                        if (J & 0x20) { SPR_SET(4);  SPR_SET(5);  }
                        if (J & 0x10) { SPR_SET(6);  SPR_SET(7);  }
                        if (J & 0x08) { SPR_SET(8);  SPR_SET(9);  }
                        if (J & 0x04) { SPR_SET(10); SPR_SET(11); }
                        if (J & 0x02) { SPR_SET(12); SPR_SET(13); }
                        if (J & 0x01) { SPR_SET(14); SPR_SET(15); }
                    }

                    if (IH > 8)
                    {
                        J = PT[16];
                        if (J)
                        {
                            if (J & 0x80) { SPR_SET(16); SPR_SET(17); }
                            if (J & 0x40) { SPR_SET(18); SPR_SET(19); }
                            if (J & 0x20) { SPR_SET(20); SPR_SET(21); }
                            if (J & 0x10) { SPR_SET(22); SPR_SET(23); }
                            if (J & 0x08) { SPR_SET(24); SPR_SET(25); }
                            if (J & 0x04) { SPR_SET(26); SPR_SET(27); }
                            if (J & 0x02) { SPR_SET(28); SPR_SET(29); }
                            if (J & 0x01) { SPR_SET(30); SPR_SET(31); }
                        }
                    }
                }
                else
                {
                    if (J)
                    {
                        if (J & 0x80) SPR_SET(0);
                        if (J & 0x40) SPR_SET(1);
                        if (J & 0x20) SPR_SET(2);
                        if (J & 0x10) SPR_SET(3);
                        if (J & 0x08) SPR_SET(4);
                        if (J & 0x04) SPR_SET(5);
                        if (J & 0x02) SPR_SET(6);
                        if (J & 0x01) SPR_SET(7);
                    }

                    if (IH > 8)
                    {
                        J = PT[16];
                        if (J)
                        {
                            if (J & 0x80) SPR_SET(8);
                            if (J & 0x40) SPR_SET(9);
                            if (J & 0x20) SPR_SET(10);
                            if (J & 0x10) SPR_SET(11);
                            if (J & 0x08) SPR_SET(12);
                            if (J & 0x04) SPR_SET(13);
                            if (J & 0x02) SPR_SET(14);
                            if (J & 0x01) SPR_SET(15);
                        }
                    }
                }
            }
        }

        OrThem >>= 1;
    }

#undef SPR_SET
#undef SPR_OR
}

// -------------------------------------------------------------------------------------
// Called only when the user has asked to zoom a Screen 7 mode. Not really playable
// in this state since the aspect ratio will be stretched horizontally but can be
// used to temporarily zoom in to read some bit of text or other hard to see area
// that might have been difficult with rendering of 512 pixels down to 256 for the DS.
// -------------------------------------------------------------------------------------
void RefreshLine7_Zoomed(u8 uY)
{
    DEBUG_REFRESH(7);

    if (!ScreenON)
    {
        memset(XBuf[drawn_frame_number&1] + (uY << 8), XPal[BGColor], 256);
    }
    else
    {
        uint16_t *P = (uint16_t *)RefreshBorder(uY);

        const u8 *src =
            ChrTab + (((int)(uY + VScroll) << 8) & ChrTabM & 0xFFFF);

        if (FlipEvenOdd && OddPage && VDP_Memory <= src - 0x10000)
            src -= 0x10000;

        // Pan horizontally through the 512-pixel source.
        // Two pixels are packed into each byte.
        src += (screenPanX >> 1);

        // Expand packed 4-bit pixels into 256 output pixels.
        for (int i = 0; i < 128; i++)
        {
            u8 v = src[i];

            P[i] = ((v & 0x0F) << 8) | ((v >> 4) & 0x0F);
        }

        ColorSprites_Zoomed(uY, (u8*)P - 32);
        CommitLine(uY);
    }
}


// --------------------------------------------------------------------
// Refresh a Screen 7 line: 512x212 pixels with 16 bitmap colors.
// Not the most common screen mode for games, but plenty of RPGs use
// it and so we keep this in fast ITCM memory for maximum throughout.
// --------------------------------------------------------------------
ITCM_CODE void RefreshLine7(u8 uY)
{
    DEBUG_REFRESH(7);

    if (zoom_screen == 2) return RefreshLine7_Zoomed(uY);

    if (!ScreenON)
    {
       memset(XBuf[drawn_frame_number&1] + (uY<<8), XPal[BGColor], 256);
    }
    else
    {
        uint8_t *P = RefreshBorder(uY);
        u32 * restrict dst32 = (u32*)P;
        const u8 *src = ChrTab+(((int)(uY+VScroll)<<8)&ChrTabM&0xFFFF);
        if (FlipEvenOdd && OddPage && VDP_Memory<=src-0x10000) src-=0x10000;

        const u32* restrict s32 = (const u32*)src;

        if ((drawn_frame_number & 1) && (myConfig.frameSkip != FS_HEAVY))
        {
            // Render B pixels
            for (int i = 0; i < 32; i++)
            {
                u32 chunk0 = *s32++;
                u32 chunk1 = *s32++;

                *dst32++ = chunk0 & 0x0F0F0F0F;
                *dst32++ = chunk1 & 0x0F0F0F0F;
            }
        }
        else
        {
            // Render A pixels
            for (int i = 0; i < 32; i++)
            {
                u32 chunk0 = *s32++;
                u32 chunk1 = *s32++;

                *dst32++ = (chunk0 & 0xF0F0F0F0) >> 4;
                *dst32++ = (chunk1 & 0xF0F0F0F0) >> 4;
            }
        }

        ColorSprites(uY, P-32);
        CommitLine(uY);
    }
}

// ---------------------------------------------------------------------------
// MSX2+ Screen 12 (YJK, YAE=0) -> approximate Screen 8 GRB332. Title screens
// and cut-scenes only, so deliberately not in ITCM and quite simplified.
// ---------------------------------------------------------------------------
static u8 yjkClamp[96] __attribute__((section(".dtcm"))) =
{
    // Input -32..-1 -> 0
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,

    // Input 0..31 -> unchanged
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
    16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,

    // Input 32..63 -> 31
    31,31,31,31,31,31,31,31,31,31,31,31,31,31,31,31,
    31,31,31,31,31,31,31,31,31,31,31,31,31,31,31,31
};


// ----------------------------------------------------------------------
// Convert one Screen 10/11 line from YJK + YAE to GRB332 in place.
// ----------------------------------------------------------------------
void Screen10_Line_InPlace(u8 *p)
{
    const u8 *clamp = yjkClamp;

    for (int x = 0; x < 256; x += 4, p += 4)
    {
        int a = p[0];
        int c = p[1];
        int d = p[2];
        int e = p[3];

        int K = ((a & 7) | ((c & 7) << 3));
        int J = ((d & 7) | ((e & 7) << 3));

        K = (K ^ 32) - 32;
        J = (J ^ 32) - 32;

        // Hoist shared lookup offsets.
        const u8 *rBase = clamp + J + 32;
        const u8 *gBase = clamp + K + 32;
        int bc = -2 * J - K + 128;

        // Pixel 0
        int Y = a >> 3;
        int r = rBase[Y];
        int g = gBase[Y];
        int b = clamp[((5 * Y + bc) >> 2)];

        p[0] = (a & 8)
            ? XPal[a >> 4]
            : (u8)(((g >> 2) << 5) | ((r >> 2) << 2) | (b >> 3));

        // Pixel 1
        Y = c >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[((5 * Y + bc) >> 2)];

        p[1] = (c & 8)
            ? XPal[c >> 4]
            : (u8)(((g >> 2) << 5) | ((r >> 2) << 2) | (b >> 3));

        // Pixel 2
        Y = d >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[((5 * Y + bc) >> 2)];

        p[2] = (d & 8)
            ? XPal[d >> 4]
            : (u8)(((g >> 2) << 5) | ((r >> 2) << 2) | (b >> 3));

        // Pixel 3
        Y = e >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[((5 * Y + bc) >> 2)];

        p[3] = (e & 8)
            ? XPal[e >> 4]
            : (u8)(((g >> 2) << 5) | ((r >> 2) << 2) | (b >> 3));
    }
}

// ----------------------------------------------------------------------
// Convert one Screen 12 scanline from YJK into GRB332 in place.
// ----------------------------------------------------------------------
void Screen12_Line_InPlace(u8 *p)
{
    const u8 *clamp = yjkClamp;

    for (int x = 0; x < 256; x += 4, p += 4)
    {
        // Read all four pixels before overwriting them.
        int a = p[0];
        int c = p[1];
        int d = p[2];
        int e = p[3];

        // Extract and sign-extend J/K.
        int K = (a & 7) | ((c & 7) << 3);
        int J = (d & 7) | ((e & 7) << 3);

        K = (K ^ 32) - 32;
        J = (J ^ 32) - 32;

        // Precompute shared lookup bases.
        const u8 *rBase = clamp + J + 32;
        const u8 *gBase = clamp + K + 32;
        int bc = -2 * J - K + 128;

        // Pixel 0
        int Y = a >> 3;
        int r = rBase[Y];
        int g = gBase[Y];
        int b = clamp[(5 * Y + bc) >> 2];

        p[0] = (u8)(((g >> 2) << 5) |
                    ((r >> 2) << 2) | (b >> 3));

        // Pixel 1
        Y = c >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[(5 * Y + bc) >> 2];

        p[1] = (u8)(((g >> 2) << 5) |
                    ((r >> 2) << 2) | (b >> 3));

        // Pixel 2
        Y = d >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[(5 * Y + bc) >> 2];

        p[2] = (u8)(((g >> 2) << 5) |
                    ((r >> 2) << 2) | (b >> 3));

        // Pixel 3
        Y = e >> 3;
        r = rBase[Y];
        g = gBase[Y];
        b = clamp[(5 * Y + bc) >> 2];

        p[3] = (u8)(((g >> 2) << 5) |
                    ((r >> 2) << 2) | (b >> 3));
    }
}

#define HScroll8 ((VDP[25] & 0x02) || (VDP[26] & 0x3F) || (VDP[27] & 7))
#define BORDER_COLOR_SCREEN8 XPal[0]

// ------------------------------------------------------------------------------
// Interleave the even and odd Screen 8 VRAM banks into 32-bit output words.
// Technically, Screen 7 also does this but we avoid the complication as there
// are no known games that care if the Screen 7 is interleaved or laid out 
// linearly in memory and Screen 7 is already a bit cumbersome for the emulation.
// ------------------------------------------------------------------------------
static inline __attribute__((always_inline)) void Interleave8LineTo(u32 *restrict out, u32 lineAddr)
{
    u32 bankOffset = (lineAddr >> 1) & 0xFFFF;
    const u32 *restrict e32 = (const u32 *)(VDP_Memory + bankOffset);
    const u32 *restrict o32 = (const u32 *)(VDP_Memory + 0x10000 + bankOffset);

    for (u32 i = 0; i < 32; i++)
    {
        u32 e = e32[i];
        u32 o = o32[i];
        u32 A = (e & 0x00FF00FF) | ((o & 0x00FF00FF) << 8);
        u32 B = ((e >> 8) & 0x00FF00FF) | (o & 0xFF00FF00);
        out[2*i]   = (A & 0xFFFF) | (B << 16);
        out[2*i+1] = (A >> 16)    | (B & 0xFFFF0000);
    }
}

// ---------------------------------------------------------------------------
// Load and rotate one aligned 32-bit pixel word for fast Screen 8 scrolling.
// ---------------------------------------------------------------------------
static inline __attribute__((always_inline)) u32 LdrRot(const u8 *p)
{
    u32 v;
    __asm__("ldr %0, [%1]" : "=r"(v) : "r"(p), "m"(*(const u32 *)((uintptr_t)p & ~3u)));
    return v;
}

// ----------------------------------------------------------------------
// Fast-render a horizontally scrolled Screen 8 scanline. Since Screen 8
// scrolling is not that common, we purposely leave this out of ITCM as
// we really don't have the space for it anyway and want to keep the more
// common paths in the fast memory.
// ----------------------------------------------------------------------
__attribute__((noinline))
static void RefreshLine8_HScrollFast(u8 *P, u32 sourceAddress)
{
    // 2-pixel quantised: hs is always even, so even/odd banks keep their natural order
    u32 hs = (((VDP[26] & 0x3F) << 3) - (VDP[27] & 7)) & 0xFE;
    u32 idx = hs >> 1;                                   // byte offset into each 128-byte bank line

    u32 bankOffset = (sourceAddress >> 1) & 0xFFFF;
    const u8 *ev = VDP_Memory + bankOffset;
    const u8 *od = VDP_Memory + 0x10000 + bankOffset;

    u32 m  = 0xFFFFFFFFu >> ((idx & 3) << 3);            // bytes kept from the previous word
    u32 er = LdrRot(ev + idx);
    u32 or_ = LdrRot(od + idx);
    u32 *restrict out = (u32 *)P;

    for (u32 k = 0; k < 32; k++)
    {
        idx = (idx + 4) & 127;                           // wraps the bank line, keeps low 2 bits
        u32 en = LdrRot(ev + idx);
        u32 on = LdrRot(od + idx);

        u32 e = en ^ ((en ^ er) & m);
        u32 o = on ^ ((on ^ or_) & m);
        er = en; or_ = on;

        u32 A = (e & 0x00FF00FF) | ((o & 0x00FF00FF) << 8);
        u32 B = ((e >> 8) & 0x00FF00FF) | (o & 0xFF00FF00);

        out[2*k]   = (A & 0xFFFF) | (B << 16);
        out[2*k+1] = (A >> 16)    | (B & 0xFFFF0000);
    }

    if (VDP[25] & 0x02)
        memset(P, BORDER_COLOR_SCREEN8, 8);
}


// ----------------------------------------------------------------------
// Render a horizontally scrolled and masked Screen 8 background line.
// Again, Screen 8 scrolling is somewhat rare so we don't use ITCM here.
// ----------------------------------------------------------------------
void RefreshLine8_HScroll(u8 uY, u8 *P, u32 sourceAddress)
{
    if (!(VDP[25] & 0x09))                    // SP2=0 and YJK off: fused fast path
    {
        RefreshLine8_HScrollFast(P, sourceAddress);
        return;
    }

    u32 buf[128] __attribute__((aligned(4)));      // 512 px worst case (SP2), lives on the DTCM stack

    u32 sp2 = VDP[25] & 0x01;
    u32 hs  = (((VDP[26] & 0x3F) << 3) - (VDP[27] & 7)) & (sp2 ? 0x1FF : 0xFF);

    u32 leftAddr = sp2 ? (sourceAddress & 0xFFFF) : sourceAddress;
    Interleave8LineTo(buf, leftAddr);
    if (sp2) Interleave8LineTo(buf + 64, leftAddr + 0x10000);

    // YJK conversion on the unscrolled source (groups of 4 are tied to VRAM, not the screen)
    if (VDP[25] & 0x08)
    {
        if (VDP[25] & 0x10)
        {
            Screen10_Line_InPlace((u8 *)buf);
            if (sp2) Screen10_Line_InPlace((u8 *)(buf + 64));
        }
        else
        {
            Screen12_Line_InPlace((u8 *)buf);
            if (sp2) Screen12_Line_InPlace((u8 *)(buf + 64));
        }
    }

    // Scroll with word loads + funnel shift (little endian: low byte = leftmost pixel)
    const u32 wmask = sp2 ? 127 : 63;
    u32 wi = hs >> 2;
    u32 r  = hs & 3;
    u32 *restrict out = (u32 *)P;

    if (r == 0)
    {
        for (u32 k = 0; k < 64; k++)
            out[k] = buf[(wi + k) & wmask];
    }
    else
    {
        u32 sh  = r << 3;
        u32 ish = 32 - sh;
        u32 a = buf[wi];
        for (u32 k = 0; k < 64; k++)
        {
            u32 b = buf[(wi + k + 1) & wmask];
            out[k] = (a >> sh) | (b << ish);
            a = b;
        }
    }

    if (VDP[25] & 0x02)                            // MSK: blank leftmost 8 pixels
        memset(P, BORDER_COLOR_SCREEN8, 8);

    if ((VDP[25] & 0x08) && uY > FLUSH_ROW_START) DC_FlushRange(P, 256);
}

// ---------------------------------------------------------------------------
// Refresh one scanline of Screen 8. There are some games that use Screen 8
// and enough cut scenes that need the speed of ITCM. If fast memory gets
// very tight, this is one candidate that might get jettisoned from fast mem.
// ---------------------------------------------------------------------------
// Faster than memcpy() and inline will force into ITCM
static inline __attribute__((always_inline)) void copy_ldm_256(void *dst, const void *src)   // 8 x 32 bytes
{
    int n = 8;
    asm volatile(
        "1: ldmia %1!, {r3-r10}\n\t"
        "   stmia %0!, {r3-r10}\n\t"
        "   subs  %2, %2, #1\n\t"
        "   bne   1b"
        : "+r"(dst), "+r"(src), "+r"(n)
        :: "r3","r4","r5","r6","r7","r8","r9","r10","memory","cc");
}


// ---------------------------------------------------------------------------
// Refresh one scanline of Screen 8. There are some games that use Screen 8
// and enough cut scenes that need the speed of ITCM. If fast memory gets
// very tight, this is one candidate that might get jettisoned from fast mem.
// ---------------------------------------------------------------------------
ITCM_CODE void RefreshLine8(u8 uY)
{
    DEBUG_REFRESH(8);

    if (unlikely(myConfig.yjkTrueColor) && (VDP[25] & 0x08))    // Optional 15-bit path for Screen 10/11/12 (see RefreshLine8_15)
    {
        RefreshLine8_15(uY);
        return;
    }

    if (!ScreenON)
    {
        memset(XBuf[drawn_frame_number&1] + (uY<<8), XPal[BGColor], 256);
    }
    else
    {
        if ((VDP[25] & 0x08) && (timingFrames & 1))
        {
            if (myConfig.frameSkip == 0)
            {
                // --------------------------------------------------------------------------------
                // Screen 10/11/12 is a bit too much for this emulation. Fortunately this is mainly
                // used for static screen images / in-game pictures so we can safely 50% frameskip.
                // --------------------------------------------------------------------------------
                skip_render = 1;
                return;
            }
        }


        u8 HasSprites = DoesScreen8LineHaveSprites(uY); // Sprite rendering on Screen 8 is expensive...
        if (HAdjust) HasSprites = 1;                    // Any horizontal adjust and we must do the expensive processing

        uint8_t *P;
        if (!HasSprites) P = (u8 *)(XBuf[drawn_frame_number&1] + ((u16)uY << 8));
        else P = RefreshBorder(uY);

        u32 sourceAddress = (u32)(ChrTab - VDP_Memory) + (((u32)(uY + VScroll) << 8) & ChrTabM & 0xFFFF);
        if (FlipEvenOdd && OddPage && sourceAddress >= 0x10000)
            sourceAddress -= 0x10000;
        sourceAddress &= 0x1FFFF;

        u32 bankOffset = (sourceAddress >> 1) & 0xFFFF;

        if (HScroll8)
        {
            RefreshLine8_HScroll(uY, P, sourceAddress);
        }
        else
        {
            const u32 *restrict e32 = (const u32 *)(VDP_Memory + bankOffset);
            const u32 *restrict o32 = (const u32 *)(VDP_Memory + 0x10000 + bankOffset);
            u32 *restrict out = (u32 *)P;

            for (u32 i = 0; i < 32; i++)
            {
                u32 e = e32[i];                 // e0 e1 e2 e3
                u32 o = o32[i];                 // o0 o1 o2 o3

                u32 A = (e & 0x00FF00FF) | ((o & 0x00FF00FF) << 8);   // e0 o0 e2 o2
                u32 B = ((e >> 8) & 0x00FF00FF) | (o & 0xFF00FF00);   // e1 o1 e3 o3

                out[2*i]   = (A & 0xFFFF) | (B << 16);                // e0 o0 e1 o1
                out[2*i+1] = (A >> 16)    | (B & 0xFFFF0000);         // e2 o2 e3 o3
            }

            // MSX2+ Screen 10 / Screen 12: convert the linear line to GRB332 before sprites
            if (VDP[25] & 0x08)
            {
                if (VDP[25] & 0x10)
                    Screen10_Line_InPlace(P);  // YJK + YAE
                else
                    Screen12_Line_InPlace(P);  // Pure YJK

                if (uY > FLUSH_ROW_START) DC_FlushRange(P, 256);
            }
        }   // <-- end of the HScroll8 / normal split

        // ---------------------------------------------------------------------------------
        // Runs for BOTH paths: background is already in P (scrolled or not)
        // ---------------------------------------------------------------------------------
        if (HasSprites)
        {
            ColorSpritesScreen8(uY, P - 32);

            u32 * restrict dst = (u32 *)(XBuf[drawn_frame_number&1] + ((u16)uY << 8));
            const u8 * restrict src = (const u8 *)(LineScratch + LS_BASE);
            copy_ldm_256(dst, src);
        }
    }
}

// -------------------------------------------------------------------------------------------------------------
// 15-bit RGB15 support for Screen 8/10/11/12 YJK rendering.
//
// Optimized YJK -> RGB15 core (ARM9 friendly)
// K/J come in as 6-bit values with bit 5 already flipped (v ^ 32) == signed value + 32, which is exactly the
// offset into yjkClamp, so no sign extension / +32 needed. Y comes in as 0..31.
// Output is two u32 words, each holding two RGB15 pixels (the 0x8000 alpha bit is ORed once per word).
// -------------------------------------------------------------------------------------------------------------
#define YJK15_PX(Y, RB, GB, BC)  ((u32)(RB)[Y] | ((u32)(GB)[Y] << 5) | ((u32)clamp[((Y) + ((Y) << 2) + (BC)) >> 2] << 10))

#define YJK15_QUAD(Y0, Y1, Y2, Y3, KI, JI, W0, W1) do {                           \
        const u8 *rB = clamp + (JI);                                              \
        const u8 *gB = clamp + (KI);                                              \
        const int bc = 224 - ((JI) << 1) - (KI);                                  \
        u32 p0 = YJK15_PX(Y0, rB, gB, bc);                                        \
        u32 p1 = YJK15_PX(Y1, rB, gB, bc);                                        \
        u32 p2 = YJK15_PX(Y2, rB, gB, bc);                                        \
        u32 p3 = YJK15_PX(Y3, rB, gB, bc);                                        \
        (W0) = (p0 | (p1 << 16)) | 0x80008000u;                                   \
        (W1) = (p2 | (p3 << 16)) | 0x80008000u;                                   \
    } while (0)

// ------------------------------------------------------------------------------------------
// Fused: 128 even + 128 odd VRAM bytes (as words) -> 256 RGB15 pixels (128 u32 stores).
// Only words i0..i1-1 are converted (8 pixels each), so a sub-span of a row can be rebuilt.
// ------------------------------------------------------------------------------------------
static inline __attribute__((always_inline)) void YjkRowFromVram(const u32 *restrict e32, const u32 *restrict o32, u16 *restrict out16, const int yae, const int i0, const int i1)
{
    const u8 *clamp = yjkClamp;
    u32 *restrict out = (u32 *)out16 + (i0 << 2);       // 8 pixels (one e word + one o word) per iteration
    for (int i = i0; i < i1; i++, out += 4)
    {
        const u32 e = e32[i];
        const u32 o = o32[i];

        // bytes of kj: K(grp0) J(grp0) K(grp1) J(grp1)  -  low 3 bits of e supply K0/J0.., o supplies the high 3
        const u32 kj = ((e & 0x07070707u) | ((o & 0x07070707u) << 3)) ^ 0x20202020u;
        const u32 ye = (e >> 3) & 0x1F1F1F1Fu;
        const u32 yo = (o >> 3) & 0x1F1F1F1Fu;

        u32 w0, w1, w2, w3;
        {
            const int Ki = kj & 0xFF, Ji = (kj >> 8) & 0xFF;
            const int a = ye & 0xFF, b = yo & 0xFF, c = (ye >> 8) & 0xFF, d = (yo >> 8) & 0xFF;
            YJK15_QUAD(a, b, c, d, Ki, Ji, w0, w1);
        }
        {
            const int Ki = (kj >> 16) & 0xFF, Ji = kj >> 24;
            const int a = (ye >> 16) & 0xFF, b = (yo >> 16) & 0xFF, c = ye >> 24, d = yo >> 24;
            YJK15_QUAD(a, b, c, d, Ki, Ji, w2, w3);
        }
        out[0] = w0; out[1] = w1; out[2] = w2; out[3] = w3;

        if (yae && unlikely(((e | o) & 0x08080808u)))      // rare: palette (YAE) pixels, patch them afterwards
        {
            u16 *q = (u16 *)out;
            if (e & 0x00000008u) q[0] = XPal16[(e >>  4) & 15];
            if (o & 0x00000008u) q[1] = XPal16[(o >>  4) & 15];
            if (e & 0x00000800u) q[2] = XPal16[(e >> 12) & 15];
            if (o & 0x00000800u) q[3] = XPal16[(o >> 12) & 15];
            if (e & 0x00080000u) q[4] = XPal16[(e >> 20) & 15];
            if (o & 0x00080000u) q[5] = XPal16[(o >> 20) & 15];
            if (e & 0x08000000u) q[6] = XPal16[e >> 28];
            if (o & 0x08000000u) q[7] = XPal16[o >> 28];
        }
    }
}

// ------------------------------------------------------------------------------------------------
// 256 already-interleaved raw bytes (natural pixel order, 64 words) -> 256 RGB15 (scrolling path)
// ------------------------------------------------------------------------------------------------
static inline __attribute__((always_inline)) void YjkLineToRgb15(const u32 *restrict p32, u16 *restrict out16, const int yae)
{
    const u8 *clamp = yjkClamp;
    u32 *restrict out = (u32 *)out16;
    for (int i = 0; i < 64; i++, out += 2)
    {
        const u32 w  = p32[i];
        const int Ki = ((w & 7) | ((w >> 5) & 0x38)) ^ 32;
        const int Ji = (((w >> 16) & 7) | ((w >> 21) & 0x38)) ^ 32;
        const int a = (w >> 3) & 31, b = (w >> 11) & 31, c = (w >> 19) & 31, d = w >> 27;
        u32 w0, w1;
        YJK15_QUAD(a, b, c, d, Ki, Ji, w0, w1);
        out[0] = w0; out[1] = w1;
        if (yae && unlikely(w & 0x08080808u))
        {
            u16 *q = (u16 *)out;
            if (w & 0x00000008u) q[0] = XPal16[(w >>  4) & 15];
            if (w & 0x00000800u) q[1] = XPal16[(w >> 12) & 15];
            if (w & 0x00080000u) q[2] = XPal16[(w >> 20) & 15];
            if (w & 0x08000000u) q[3] = XPal16[w >> 28];
        }
    }
}

void Screen10_Line_ToRGB15(const u32 *p, u16 *out) { YjkLineToRgb15(p, out, 1); }   // YJK + YAE
void Screen12_Line_ToRGB15(const u32 *p, u16 *out) { YjkLineToRgb15(p, out, 0); }   // Pure YJK

static u16 YjkShift15[256] ALIGN(4);    // converted YJK line waiting to be shifted by R#18
static u16 YjkLine15[512]  ALIGN(4);    // one converted (unscrolled) YJK line, up to 512 pixels with SP2

// Row cache. For each XBuf16 row: a signature of the exact source data and VDP state that produced the row is kept.
// (0 = unknown/dirty, e.g. sprites were drawn over it). Static pictures cost a signature pass instead of a full conversion.
static u32 Yjk15Sig[256];

// Background cache for rows that get sprites drawn over them. Sprites leave a dirty span in the row, but the rest
// of it is still pristine background. If the background signature is unchanged, only that span (in 8-pixel
// words) has to be reconverted instead of the whole row. BgSig 0 = unknown (scrolled / shifted / blank rows).
static u32 Yjk15BgSig[256];
static u8  Yjk15DirtyL[256], Yjk15DirtyR[256];

static u32 Yjk15Signature(const u32 *restrict e32, const u32 *restrict o32, u32 mix)
{
    u32 h = mix;
    for (int i = 0; i < 32; i++)
    {
        h = ((h << 5) | (h >> 27)) ^ e32[i];  h *= 0x9E3779B1u;
        h = ((h << 5) | (h >> 27)) ^ o32[i];  h *= 0x9E3779B1u;
    }
    h ^= h >> 16;
    return h ? h : 1;
}

// ----------------------------------------------------------------------
// Scroll a 15-bit YJK row after converting the unscrolled source.
// ----------------------------------------------------------------------
static void RefreshLine8_HScroll15(u32 sourceAddress, u16 *dst16)
{
    u32 buf[128] __attribute__((aligned(4)));      // 512 px worst case (SP2)

    u32 sp2 = VDP[25] & 0x01;
    u32 hs  = (((VDP[26] & 0x3F) << 3) - (VDP[27] & 7)) & (sp2 ? 0x1FF : 0xFF);

    u32 leftAddr = sp2 ? (sourceAddress & 0xFFFF) : sourceAddress;
    Interleave8LineTo(buf, leftAddr);
    if (sp2) Interleave8LineTo(buf + 64, leftAddr + 0x10000);

    if (VDP[25] & 0x10)
    {
        Screen10_Line_ToRGB15(buf, YjkLine15);
        if (sp2) Screen10_Line_ToRGB15(buf + 64, YjkLine15 + 256);
    }
    else
    {
        Screen12_Line_ToRGB15(buf, YjkLine15);
        if (sp2) Screen12_Line_ToRGB15(buf + 64, YjkLine15 + 256);
    }

    const u32 pmask = sp2 ? 511 : 255;
    if (!(hs & 1))      // Even scroll: two aligned block copies (32-bit) instead of a masked 16-bit loop
    {
        u32 n1 = pmask + 1 - hs;
        if (n1 > 256) n1 = 256;
        memcpy(dst16, YjkLine15 + hs, n1 * 2);
        if (n1 < 256) memcpy(dst16 + n1, YjkLine15, (256 - n1) * 2);
    }
    else
    {
        for (u32 k = 0; k < 256; k++)
            dst16[k] = YjkLine15[(hs + k) & pmask];
    }

    if (VDP[25] & 0x02)                            // MSK: blank leftmost 8 pixels
        Fill16(dst16, XPal16[0], 8);
}

// ----------------------------------------------------------------------
// Refresh a Screen 8/10/11/12 line through the RGB15 YJK output path.
// ----------------------------------------------------------------------
void RefreshLine8_15(u8 uY)
{
    u16 *dstRow = XBuf16 + ((u16)uY << 8);
    u32 *sigp = &Yjk15Sig[uY];

    if (!ScreenON)
    {
        Fill16(dstRow, XPal16[BGColor], 256);
        *sigp = 0;
        Yjk15BgSig[uY] = 0;
        return;
    }

    if (timingFrames & 1)
    {
        if (myConfig.frameSkip == 0)
        {
            // Same 50% frameskip for Screen 10/11/12 as the 8-bit path.
            skip_render = 1;
            return;
        }
    }

    const u8 HasSprites = DoesScreen8LineHaveSprites(uY);
    const int yae = (VDP[25] & 0x10);

    // R#18 horizontal adjust: build the line in YjkShift15 when it shifts, then slide it into the frame buffer.
    const int yjkShift = (HAdjust & ~1);
    u16 *yjkDst = yjkShift ? YjkShift15 : dstRow;

    u32 sourceAddress = (u32)(ChrTab - VDP_Memory) + (((u32)(uY + VScroll) << 8) & ChrTabM & 0xFFFF);
    if (FlipEvenOdd && OddPage && sourceAddress >= 0x10000)
        sourceAddress -= 0x10000;
    sourceAddress &= 0x1FFFF;

    u32 sig = 0;
    u32 bgOut = 0, dl = 0, dr = 0;      // Background state to remember for this row (see Yjk15BgSig)

    // R#26/27 scroll needs the slow scrolled path. The R#25 MSK bit (blank left 8 pixels) alone does not: it stays on
    // the cached path and just gets the 8 pixel fill applied after the conversion.
    const int hscroll = (VDP[26] & 0x3F) || (VDP[27] & 7);
    const int msk     = VDP[25] & 0x02;

    if (hscroll)
    {
        RefreshLine8_HScroll15(sourceAddress, yjkDst);
    }
    else
    {
        if (VDP[25] & 0x01) sourceAddress &= 0xFFFF;      // SP2: the left page is always page 0 (same as RefreshLine8_HScroll15)

        u32 bankOffset = (sourceAddress >> 1) & 0xFFFF;
        const u32 *restrict e32 = (const u32 *)(VDP_Memory + bankOffset);
        const u32 *restrict o32 = (const u32 *)(VDP_Memory + 0x10000 + bankOffset);

        u32 mix = ((u32)VDP[25] << 8) ^ ((u32)(yjkShift & 0xFF) << 16) ^ 0x5A5A0000u;
        if (yae)      mix ^= Pal15Epoch * 0x9E3779B1u;           // Palette pixels depend on the palette
        if (yjkShift) mix ^= (u32)XPal16[BGColor] * 0x85EBCA6Bu; // ...and so does the border fill
        if (msk)      mix ^= (u32)XPal16[0] * 0xC2B2AE35u;       // ...and the MSK fill colour

        u32 bgsig = 0;
        if (!HasSprites || !yjkShift) bgsig = Yjk15Signature(e32, o32, mix);

        if (!HasSprites)
        {
            sig = bgsig;
            if (*sigp == sig)                                        // This buffer's row is already exactly right
            {
                if (!yjkShift) { Yjk15BgSig[uY] = sig; Yjk15DirtyL[uY] = Yjk15DirtyR[uY] = 0; }
                return;
            }
        }

        if (!yjkShift && Yjk15BgSig[uY] == bgsig)
        {
            // Same background as last time, only the span the sprites touched needs rebuilding (often nothing)
            const int a = Yjk15DirtyL[uY], b = Yjk15DirtyR[uY];
            if (a < b)
            {
                if (yae) YjkRowFromVram(e32, o32, dstRow, 1, a, b);
                else     YjkRowFromVram(e32, o32, dstRow, 0, a, b);
                if (msk && a == 0) Fill16(dstRow, XPal16[0], 8);   // The repair overwrote the masked pixels
            }
        }
        else
        {
            if (yae) YjkRowFromVram(e32, o32, yjkDst, 1, 0, 32);   // YJK + YAE
            else     YjkRowFromVram(e32, o32, yjkDst, 0, 0, 32);   // Pure YJK
            if (msk) Fill16(yjkDst, XPal16[0], 8);                  // MSK: blank leftmost 8 pixels (before any R#18 shift)
        }

        if (!yjkShift) bgOut = bgsig;
    }

    if (yjkShift > 0)           // Shift right: border on the left
    {
        Fill16(dstRow, XPal16[BGColor], yjkShift);
        memcpy(dstRow + yjkShift, YjkShift15, (256 - yjkShift) * 2);
    }
    else if (yjkShift < 0)      // Shift left: border on the right
    {
        int n = -yjkShift;
        memcpy(dstRow, YjkShift15 + n, (256 - n) * 2);
        Fill16(dstRow + 256 - n, XPal16[BGColor], n);
    }

    if (HasSprites)
    {
        Spr15MinX = 256; Spr15MaxX = 0;
        Spr15Dst = dstRow;
        Spr15Shift = yjkShift;
        ColorSpritesScreen8(uY, LineScratch + LS_BASE - 32);
        Spr15Dst = NULL;

        if (Spr15MinX < Spr15MaxX) { dl = Spr15MinX >> 3; dr = (Spr15MaxX + 7) >> 3; }   // dirty span in 8-pixel words
        sig = 0;                                    // Never reusable as a finished row...
    }

    Yjk15BgSig[uY] = bgOut;
    Yjk15DirtyL[uY] = dl;
    Yjk15DirtyR[uY] = dr;

    *sigp = sig;                    // 0 (dirty) for sprite and scrolled lines
    if (uY > FLUSH_ROW_START) DC_FlushRange(dstRow, 512);
}

// --------------------------------------------------------------------------
// Refresh an 80-column Screen 0 line at 1:1 zoom. No need to keep this in
// fast ITCM memory as it's a rare mode and generally not used for gameplay.
// --------------------------------------------------------------------------
void RefreshLine80_Zoomed(u8 Y)
{
    u8 *P = XBuf[drawn_frame_number&1] + (Y << 8);
    const u8 BC = XPal[BGColor];
    const u8 FC = XPal[FGColor];

    if (!ScreenON)
    {
        memset(P, BC, 256);
        return;
    }

    const u8 *T = ChrTab + (Y >> 3) * 80;
    const u8 Offset = Y & 7;

    u16 pan = screenPanX;
    if (pan > 256)
        pan = 256;

    /*
     * The 480-pixel text line is centered in a 512-pixel
     * virtual line, so text begins at virtual X = 16.
     */
    int textStart = (int)pan - 16;

    /*
     * Everything before the text is border.
     */
    if (textStart < 0)
    {
        int border = -textStart;
        if (border > 256)
            border = 256;

        memset(P, BC, border);
        P += border;
        textStart = 0;
    }

    /*
     * textStart is now the source pixel within the 480-pixel
     * text line.  Walk through the characters sequentially.
     */
    int charX = textStart / 6;
    int pixelX = textStart - charX * 6;

    if (charX >= 80)
    {
        memset(P, BC, 256 - (P - (XBuf[drawn_frame_number&1] + (Y << 8))));
        return;
    }

    u8 K = ChrGen[((int)T[charX] << 3) + Offset];

    int remaining = 256 - (int)(P - (XBuf[drawn_frame_number&1] + (Y << 8)));

    /*
     * Render pixels sequentially, but write four pixels at
     * a time whenever possible.
     */
    while (remaining >= 4 && charX < 80)
    {
        u8 p0 = (K & (0x80 >> pixelX)) ? FC : BC;

        pixelX++;
        if (pixelX == 6)
        {
            pixelX = 0;
            charX++;

            if (charX < 80)
                K = ChrGen[((int)T[charX] << 3) + Offset];
        }

        u8 p1 = (K & (0x80 >> pixelX)) ? FC : BC;

        pixelX++;
        if (pixelX == 6)
        {
            pixelX = 0;
            charX++;

            if (charX < 80)
                K = ChrGen[((int)T[charX] << 3) + Offset];
        }

        u8 p2 = (K & (0x80 >> pixelX)) ? FC : BC;

        pixelX++;
        if (pixelX == 6)
        {
            pixelX = 0;
            charX++;

            if (charX < 80)
                K = ChrGen[((int)T[charX] << 3) + Offset];
        }

        u8 p3 = (K & (0x80 >> pixelX)) ? FC : BC;

        pixelX++;
        if (pixelX == 6)
        {
            pixelX = 0;
            charX++;

            if (charX < 80)
                K = ChrGen[((int)T[charX] << 3) + Offset];
        }

        *(u32 *)P =
            (u32)p0 |
            ((u32)p1 << 8) |
            ((u32)p2 << 16) |
            ((u32)p3 << 24);

        P += 4;
        remaining -= 4;
    }

    /*
     * Finish the final 0..3 pixels.
     */
    while (remaining-- > 0)
    {
        if (charX < 80)
        {
            *P++ = (K & (0x80 >> pixelX)) ? FC : BC;

            pixelX++;
            if (pixelX == 6)
            {
                pixelX = 0;
                charX++;

                if (charX < 80)
                    K = ChrGen[((int)T[charX] << 3) + Offset];
            }
        }
        else
        {
            *P++ = BC;
        }
    }
}


// ----------------------------------------------------------------------
// Refresh an 80-column Screen 0 line with 6-to-3 pixel reduction. Not
// used for gameplay generally and can stay out of fast ITCM memory.
// ----------------------------------------------------------------------
void RefreshLine80(u8 Y)
{
    register u8 *T;
    register u8 *P;
    register u8 K;
    register u8 Offset;
    register u8 FC, BC;

    DEBUG_REFRESH(9);

    if (zoom_screen == 2)
    {
        return RefreshLine80_Zoomed(Y);
    }

    P = XBuf[drawn_frame_number&1] + (Y << 8);
    BC = XPal[BGColor];
    FC = XPal[FGColor];

    if (!ScreenON)
    {
        memset(P, BC, 256);
        return;
    }

    T = ChrTab + (Y >> 3) * 80;
    Offset = Y & 0x07;

    memset(P, BC, 8);
    P += 8;

    /*
     * Four characters = 12 output pixels = three 32-bit writes.
     *
     * This avoids the overlapping-write problem from trying
     * to write 4 bytes while advancing only 3 bytes.
     */
    for (int X = 0; X < 80; X += 4)
    {
        K = ChrGen[((int)T[0] << 3) + Offset];

        u32 W0 =
            (u32)((K & 0xC0) ? FC : BC) |
            ((u32)((K & 0x30) ? FC : BC) << 8) |
            ((u32)((K & 0x0C) ? FC : BC) << 16);

        K = ChrGen[((int)T[1] << 3) + Offset];

        W0 |= (u32)((K & 0xC0) ? FC : BC) << 24;

        /*
         * First 3 pixels from character 0 plus first pixel
         * from character 1.
         */
        *(u32 *)P = W0;
        P += 4;

        /*
         * Remaining two pixels from character 1.
         */
        u32 W1 =
            (u32)((K & 0x30) ? FC : BC) |
            ((u32)((K & 0x0C) ? FC : BC) << 8);

        K = ChrGen[((int)T[2] << 3) + Offset];

        W1 |= (u32)((K & 0xC0) ? FC : BC) << 16;

        K = ChrGen[((int)T[3] << 3) + Offset];

        W1 |= (u32)((K & 0xC0) ? FC : BC) << 24;

        *(u32 *)P = W1;
        P += 4;

        /*
         * Remaining two pixels from character 2 and all
         * three pixels from character 3.
         */
        u32 W2 =
            (u32)((K & 0x30) ? FC : BC) |
            ((u32)((K & 0x0C) ? FC : BC) << 8);

        K = ChrGen[((int)T[2] << 3) + Offset];

        /*
         * Oops — character 2 was overwritten above, so rebuild
         * it here explicitly.
         */
        W2 =
            (u32)((K & 0x30) ? FC : BC) |
            ((u32)((K & 0x0C) ? FC : BC) << 8);

        K = ChrGen[((int)T[3] << 3) + Offset];

        W2 |= (u32)((K & 0xC0) ? FC : BC) << 16;
        W2 |= (u32)((K & 0x30) ? FC : BC) << 24;

        *(u32 *)P = W2;
        P += 4;

        T += 4;
    }

    memset(P, BC, 8);
}


/*********************************************************************************
 * Emulator calls this function to write byte 'value' into a VDP register 'iReg'
 * Called frequently enough that we would like to put it in ITCM but it tends to
 * overflow the tiny space remaining so we keep it out for now...
 ********************************************************************************/

//The VDP Video Modes (BASIC Screen 0-8) is selected by the Bits M1-M5 of VDP Register 0 and 1. The relationship between the bits and the screen is:
//  M1 M2 M5 M4 M3  Screen format
//  1  0  0  0  0   Text       40x24             (BASIC SCREEN 0)
//  0  0  0  0  0   Half text  32x24             (BASIC SCREEN 1)
//  0  0  0  0  1   Hi resolution 256x192        (BASIC SCREEN 2)
//  0  1  0  0  0   Multicolor   4x4pix blocks   (BASIC SCREEN 3)
//  ----Below MSX2 only----
//  0  0  0  1  0   Screen2 with 8 Sprites/Line  (BASIC SCREEN 4)
//  0  0  0  1  1   256*212, 16  colors/pixel    (BASIC SCREEN 5)
//  0  0  1  0  0   512*212, 4   colors/pixel    (BASIC SCREEN 6)
//  0  0  1  0  1   512*212, 16  colors/pixel    (BASIC SCREEN 7)
//  0  0  1  1  1   256*212, 256 colors/pixel    (BASIC SCREEN 8)
//  1  0  0  1  0   Text 80x24                   (BASIC SCREEN 0, WIDTH 80)
void CheckNewMode(void)
{
  u16 newMode;

  // Figure out new screen mode number:
  // This yields:  M1 M2 M5 M4 M3 - this matches the table above
  switch(((VDP[0]&0x0E)>>1)|(VDP[1]&0x18))
  {
    case 0x10: newMode=0;break;
    case 0x00: newMode=1;break;
    case 0x01: newMode=2;break;
    case 0x08: newMode=3;break;
    case 0x02: newMode=4;break;
    case 0x03: newMode=5;break;
    case 0x04: newMode=6;break;
    case 0x05: newMode=7;break;
    case 0x07: newMode=8;break;
    case 0x12: newMode=9;break; // Screen 0 with 80 columns... not REALLY screen 9
    default:   newMode=ScrMode;break;
  }

  ScrMode=newMode;
  
  // See if we should be using 15-bit color (for YJK modes) or 8-bit color
  if (VDP15_Active())
  {
      setup_emulation_RGB15();
  }
  else
  {
      setup_emulation_BP8();
  }  

  RefreshLine = SCR[ScrMode].Refresh;
  OH = SprHeights[VDP[1]&0x03];
  IH = SprHeights[VDP[1]&0x02];

  if (myConfig.machineType == MACHINE_MSX1)
  {
      u32 VRAMMask = 0x3FFF;
      ChrTab=VDP_Memory+(((int)(VDP[2]&SCR[ScrMode].R2)<<10)&VRAMMask);
      ColTab=VDP_Memory+(((int)(VDP[3]&SCR[ScrMode].R3)<<6)&VRAMMask);
      ChrGen=VDP_Memory+(((int)(VDP[4]&SCR[ScrMode].R4)<<11)&VRAMMask);
      SprTab=VDP_Memory+(((int)(VDP[5]&SCR[ScrMode].R5)<<7)&VRAMMask);
      SprGen=VDP_Memory+(((int)(VDP[6])<<11)&VRAMMask);

      ChrTabM = ((int)(VDP[2]|(u8)~SCR[ScrMode].M2)<<10)|0x03FF;
      ColTabM = ((int)(VDP[3]|(u8)~SCR[ScrMode].M3)<<6) |0x003F;
      ChrGenM = ((int)(VDP[4]|(u8)~SCR[ScrMode].M4)<<11)|0x07FF;
      SprTabM = ((int)(VDP[5]|(u8)~SCR[ScrMode].M5)<<7) |0x007F;
  }
  else
  {
      u32 I=(ScrMode>6) ? 11:10;
      ChrTab=VDP_Memory+(((int)(VDP[2]&SCR[ScrMode].R2)<<I));
      ChrGen=VDP_Memory+(((int)(VDP[4]&SCR[ScrMode].R4)<<11));
      ColTab=VDP_Memory+(((int)(VDP[3]&SCR[ScrMode].R3)<<6)) + ((int)VDP[10]<<14);
      SprTab=VDP_Memory+(((int)(VDP[5]&SCR[ScrMode].R5)<<7)) + ((int)VDP[11]<<15);
      SprGen=VDP_Memory+((int)(VDP[6]<<11));

      ChrTabM = ((int)(VDP[2]|(u8)~SCR[ScrMode].M2)<<I)|((1<<I)-1);
      ChrGenM = ((int)(VDP[4]|(u8)~SCR[ScrMode].M4)<<11)|0x07FF;
      ColTabM = ((int)(VDP[3]|(u8)~SCR[ScrMode].M3)<<6) |0x1C03F;
      SprTabM = ((int)(VDP[5]|(u8)~SCR[ScrMode].M5)<<7) |0x1807F;
  }

  handle_transparency();
}


// ---------------------------------------------------------------------------
// Write a V9938 control or data register and update derived emulation state.
// ---------------------------------------------------------------------------
ITCM_CODE void Write9938(u8 iReg, u8 value)
{
  /* There are VDP registers - map down to these and mask off irrelevant bits */
  if (myConfig.machineType == MACHINE_MSX1)
  {
    iReg &= 0x07;
    value &= VDP9918_RegisterMasks[iReg];
  }
  else
  {
    iReg &= 0x3f;
    value &= VDP9958_RegisterMasks[iReg];
  }

  // --------------------------------------------------------------------------
  // The overscan trick is when the system is configured for 212 scanline mode
  // and then when the 192 scanline boundary is passed, the game sets the 192
  // scanline mode and the hardware is fooled into not generating a VBLANK.
  // --------------------------------------------------------------------------
  if (iReg == 9)
  {
      if ((VDP[9] & 0x80) && (!(value & 0x80)) && (CurLine > 192))
      {
          overscan_trick = 1;
      }
  }

  /* Store value into the register */
  VDP[iReg]=value;

   /* Depending on the register, do... */
  switch (iReg)
  {
    case 0:
        if((VDPStatus[1]&0x01)&&!(value&0x10)) // Clearing the VDP Line interrupt can drop the IRQ
        {
            VDPStatus[1]&=0xFE;
            SetVDPIRQ(VDP_IRQ_LINE, 0);
        }
        break;

    case 1:
        if(VDPStatus[0]&0x80) SetVDPIRQ(VDP_IRQ_VBLANK, value&0x20? 1:0);
        break;

    case 7:
      FGColor=value>>4;
      BGColor=value&0x0F;
      break;

    case 10:
    case 11:
      ColTab=VDP_Memory+(((int)(VDP[3]&SCR[ScrMode].R3)<<6)) + ((int)VDP[10]<<14);
      SprTab=VDP_Memory+(((int)(VDP[5]&SCR[ScrMode].R5)<<7)) + ((int)VDP[11]<<15);
      break;

    case 14:
        VPAGE=VDP_Memory+((int)VDP[14]<<14);
        VPAGE8=VDP_Memory+((int)VDP[14]<<13);
        break;

    case 44: VDPWrite(value); break;
    case 46: VDPDraw(value);break;
  }

  // ---------------------------------------------------------------------------------------
  // If any of the base registers change... check for new mode and recompute VRAM pointers.
  // ---------------------------------------------------------------------------------------
  if (iReg <= 11 || iReg == 25) CheckNewMode();
}


// ----------------------------------------------------------------------
// Read a value from the VDP data port and advance the VRAM address.
// ----------------------------------------------------------------------
ITCM_CODE byte RdData9938(void)
{
  byte data = VDPDlatch;

  VDPDlatch = (ScrMode == 8)  ? *VDP9938Screen8DataPointer() : VPAGE[VAddr];
  VAddr = (VAddr+1)&0x3FFF;

  if(!VAddr&&(ScrMode>3))
  {
    VDP[14]=(VDP[14]+1)&7;
    VPAGE=VDP_Memory+((int)VDP[14]<<14);
    VPAGE8=VDP_Memory+((int)VDP[14]<<13);
  }

  VDPCtrlLatch = 0;

  return(data);
}


// ----------------------------------------------------------------------
// Write an indirect V9938 register through port 0x9B.
// ----------------------------------------------------------------------
ITCM_CODE void IndirectRegWrite9938(u8 Value)
{
    u8 reg = VDP[17] & 0x3F;

    // Port 0x9B is the indirect register-write port: the value is written
    // into the register pointed to by R#17. R#17 bit 7 (0x80) is the auto
    // increment inhibit flag; when it is CLEAR the pointer auto-increments.
    // Bit 6 is always 0.  Register R#17 is never overwritten via this.
    if (reg != 17)
    {
        Write9938(reg, Value);
    }

    // Allow auto-increment?
    if ((VDP[17] & 0x80) == 0)
    {
        reg = (reg+1) & 0x3F;
        VDP[17] = (VDP[17] & 0x80) | reg;
    }
}

// ----------------------------------------------------------------------
// Write to the VDP control port and update the address or register latch.
// ----------------------------------------------------------------------
ITCM_CODE void WrCtrl9938(byte value)
{
  if(VDPCtrlLatch)  // Write the high byte of the video address
  {
    VDPCtrlLatch=0; // Set the VDP flip-flop so we do the low byte next

    if (value & 0x80)
    {
        // Covers 0x80 and 0xC0 (Bit 7 is set)
        Write9938(value & 0x3F, ALatch);
    }
    else
    {
        // Covers 0x00 and 0x40 (Bit 7 is cleared)
        VAddr = (((uint16_t)value << 8) + ALatch) & 0x3FFF;

        /* When set for reading (Bit 6 is 0, i.e., case 0x00), perform first read */
        if (!(value & 0x40))
        {
            VDPDlatch = (ScrMode == 8) ? *VDP9938Screen8DataPointer() : VPAGE[VAddr];
            VAddr = (VAddr + 1) & 0x3FFF;
            if (!VAddr && (ScrMode > 3))
            {
                VDP[14] = (VDP[14] + 1) & 7;
                VPAGE = VDP_Memory + ((int)VDP[14] << 14);
                VPAGE8 = VDP_Memory + ((int)VDP[14] << 13);
            }
        }
    }
  }
  else  // Write the low byte of the video address / control register
  {
      VDPCtrlLatch=1;   // Set the VDP flip-flow so we do the high byte next
      ALatch=value;
  }
}

// ----------------------------------------------------------------------
// Read a VDP status register from the control port.
// ----------------------------------------------------------------------
ITCM_CODE byte RdCtrl9938(void)
{
  byte data = VDPStatus[VDP[15]];
  VDPCtrlLatch = 0;

  if (VDP[15] == 0) // Status register 0
  {
      VDPStatus[0] &= 0x1F; // Top bits are cleared on a read... This clears the VBLANK interrupt.
      SetVDPIRQ(VDP_IRQ_VBLANK, 0);
  }
  else if (VDP[15] == 1) // Status register 1
  {
      VDPStatus[1] &= 0xFE;  // Clear the LINE interrupt.
      SetVDPIRQ(VDP_IRQ_LINE, 0);
      data |= vdp_type;
  }
  else if (VDP[15] == 2) // Status register 2
  {
      // Check if we are in the visible screen area
      if (CurLine < VDP9938_START_LINE || CurLine >= VDP9938_END_LINE)
      {
          data |= 0x40; // We are in VBLANK
      }
      else
      {
          data &= ~0x40; // We are in active drawing area
      }

      // A standard scanline has 228 Z80 cycles. H-Blank typically kicks in
      // roughly around cycle 170-174 depending on display widths. This isn't
      // accurate but it's good enough for most games that need the bit.
      if (CPU.ICount < 54)
      {
          data |= 0x20; // Set HR Flag (Bit 5) -> We are inside H-Blank
      }
      else
      {
          data &= ~0x20; // We are in active scanline
      }

      if (frame_number & 1) data |= 0x02; else data &= ~0x02; // Even vs Odd frame
  }
  else if (VDP[15] == 7)
  {
      data=VDPStatus[7]=VDP[44]=VDPRead();
  }
  else
  {
      //debug[VDP[15]]++;
  }

  return(data);
}


// -------------------------------------------------------------------------------
// A bit of a hack for split screen scrolling games. Because our timing isn't
// perfectly cycle-accurate, when we have split screen games trigger a horizontal
// line interrupt mid-frame, we go back and refresh the lines directly above it
// so they look correct. Prevents bits of jitter and artifacts from showing right
// at the point of the screen split. Not perfect... but what is?
// -------------------------------------------------------------------------------
void RefereshPreviousLine(void)
{
    int refresh_line = CurLine-1;
    if (myConfig.splitRefresh == 2)
    {
        if ((refresh_line >= VDP9938_START_LINE) && (refresh_line < VDP9938_END_LINE)) RefreshLine(refresh_line - VDP9938_START_LINE);
    }
    if (myConfig.splitRefresh)
    {
        if ((CurLine >= VDP9938_START_LINE) && (CurLine < VDP9938_END_LINE)) RefreshLine(CurLine - VDP9938_START_LINE);
    }
}


// ----------------------------------------------------------------------
// Run one V9938 scanline cycle and update interrupts and the display.
// ----------------------------------------------------------------------
ITCM_CODE void Loop9938(void)
{
  // Get the 0-indexed display scanline relative to the active display area
  int scanline = CurLine - VDP9938_START_LINE;

  // Perform the absolute V9938 match check (accounts for vertical scroll R#23)
  // VDP[23] is the Vertical Scroll Offset, VDP[19] is the Line Interrupt Register
  if (((scanline + VDP[23]) & 255) == VDP[19])
  {
      VDPStatus[1] |= 0x01; // Set FH flag in S#1
      if (VDP9938_LineSync)
      {
         SetVDPIRQ(VDP_IRQ_LINE, 1);
      }
  }
  else if (!(VDP[0] & 0x10)) // Clear the FH flag if IE1 is explicitly lowered by the CPU.
  {
      VDPStatus[1] &= 0xFE;         // If IE1 (R#0 bit 4) is lowered, FH flag is forced low
      SetVDPIRQ(VDP_IRQ_LINE, 0);   // And ensure the IRQ is not set for the Line Interrupt
  }

  if (++CurLine >= VDP9938_LINES)   // Are we at the end of the frame? If so, reset line coincidence.
  {
      CurLine=0;
      VDPStatus[1]&=0xFE;
      SetVDPIRQ(VDP_IRQ_LINE, 0);
  }
  else // If refreshing display area, call scanline handler...
  if ((CurLine >= VDP9938_START_LINE) && (CurLine < VDP9938_END_LINE + (myConfig.overscan ? 12:0)))
  {
      u8 scan_sprites = 0;

      // ---------------------------------------------------------------
      // On the DS-Lite/Phat, we have to frameskip some frames...
      // ---------------------------------------------------------------
      if (frame_draw_mask[myConfig.frameSkip][timingFrames & 0xF])
      {
          // ---------------------------------------------------------------
          // We can only show 192 lines... so only refresh the line if the
          // line will actually be one of the ones rendered to the DS LCD.
          // ---------------------------------------------------------------
          int first_visible_line = VDP9938_START_LINE;
          if ((VDP[9] & 0x80) || myConfig.overscan) first_visible_line += myConfig.yOffset+temp_offset;

          if ((CurLine >= first_visible_line) &&  (CurLine < (first_visible_line+(myConfig.scaleScreen ? (myConfig.overscan ? 224:212):192))))
          {
              RefreshLine(CurLine - VDP9938_START_LINE);
          }
          else
          {
              scan_sprites = 1; // We still need to scan sprites
          }
      }
      else
      {
          skip_render  = 1; // This whole frame is skipped
          scan_sprites = 1; // But we still need to scan sprites
      }

      // ----------------------------------------------------------
      // If we are not rendering this scanline for whatever reason
      // directly above, we still scan the spites on the line...
      // ----------------------------------------------------------
      if (scan_sprites)
      {
          unsigned int tmp;
          if (ScrMode < 4)
            ScanSprites(CurLine - VDP9938_START_LINE, &tmp);    // Skip rendering - but still scan sprites for the 5th sprite flag
          else
            ScanColorSprites(CurLine - VDP9938_START_LINE);     // Skip rendering - but still scan sprites for the 9th sprite flag
      }

      // ---------------------------------------------------------------------
      // Some programs require that we handle collisions more frequently
      // than just end of frame. So we check every 92 scanlines (or never if
      // we are the older DS-Lite/Phat). This is somewhat CPU intensive so
      // we are careful how often we run it - especially on older hardware.
      // CheckSprites() is always called when the frame ends further below.
      // ---------------------------------------------------------------------
      if ((CurLine % (isDSiMode() ? 92:999)) == 0)
      {
          if(!(VDPStatus[0]&VDP9938_STAT_OVRLAP)) // If not already in collision...
          {
            if(CheckSprites()) VDPStatus[0] |= VDP9938_STAT_OVRLAP; // Set the collision bit
          }
      }
  }
  
  // ----------------------------------------------
  // Check if it's time for the emulated VBlank...
  // ----------------------------------------------
  if (CurLine == VDP9938_END_LINE)
  {
      // -------------------------------------
      // !!!Into the Vertical Blank!!!
      // -------------------------------------
      if (!skip_render)
      {
          drawn_frame_number++; // This one is for A/B pixels for the 512px modes... and must track only frames drawn
      }
      frame_number++; // This one tracks all frames... drawn or skipped

      // The Vertical Blank interrupt is skipped if we are configured for Overscan and the overscan trick was used this frame.
      if (!myConfig.overscan || !overscan_trick)
      {
          /* Generate IRQ when enabled and when VBlank flag goes up */
          if (VDP9938_VBlankON && !(VDPStatus[0]&VDP9938_STAT_VBLANK))
          {
              SetVDPIRQ(VDP_IRQ_VBLANK, 1);
          }

          /* Set VBlank status flag */
          VDPStatus[0] |= VDP9938_STAT_VBLANK;
      }

      /* Set Sprite Collision status flag */
      if(!(VDPStatus[0]&VDP9938_STAT_OVRLAP))
      {
          if(CheckSprites()) VDPStatus[0] |= VDP9938_STAT_OVRLAP;
      }

      // Get ready for the next frame... clear the sprite Occupancy buffer
      memset(OccBuf, 0, sizeof(OccBuf));
      CurrentEpochSaved = 0;  // Will be immediately incremented to 1 and so not match our cleared OccBuf[]
  }
}


// -------------------------------------------------------------------------------
// Reset the VDP and related helper variables. Called before any game starts...
// -------------------------------------------------------------------------------
void Reset9938(void)
{
    // Set universal and unchaning GGGRRRBB palette
    for (int idx=0; idx < 256; idx++)
    {
        uint8_t green = (idx >> 5) & 0x07;
        uint8_t red   = (idx >> 2) & 0x07;
        uint8_t blue  = (idx >> 0) & 0x03;

        BG_PALETTE[idx] = RGB15(red<<2,green<<2,blue<<3);
    }

    BG_PALETTE[4] = RGB15(1,1,1);   // We need a real black... and index 4 was already very close!

    BuildGrb332LUT();               // Needed by the 15-bit path and by compat palette writes

    // Set the XPal[] palette index array for Legacy colors
    for (int idx=0; idx<16; idx++)
    {
        u8 g3 = (VDP9918A_palette[idx*3+1] >> 5) & 0x07;
        u8 r3 = (VDP9918A_palette[idx*3+0] >> 5) & 0x07;
        u8 b2 = (VDP9918A_palette[idx*3+2] >> 6) & 0x03;

        u8 byte = (g3 << 5) | (r3 << 2) | b2;
        XPal[idx] = byte ? byte : 4; // Never land back on transparent. Index 4 is our black.

        // 15-bit palette: the full 8-bit 9918 colors reduced to 5-5-5
        XPal16[idx] = ARGB16(1, VDP9918A_palette[idx*3+0] >> 3, VDP9918A_palette[idx*3+1] >> 3, VDP9918A_palette[idx*3+2] >> 3);
    }

    XPal[0] =  XPalReal0 = 0;   // Always transparency to start
    XPal16[0] = XPalReal0_16 = ARGB16(1,0,0,0);
    XPal[16] = 4;   // Set to 'almost black' for left border mask (not accurate but we don't show border anyway!)

    memset(XBuf,        0x00, sizeof(XBuf));         // Ensure the A:B buffers are clear
    memset(Yjk15BgSig,  0x00, sizeof(Yjk15BgSig));   // Ensure YJK memory is clear to start
    memset(Yjk15DirtyL, 0x00, sizeof(Yjk15DirtyL));  // Ensure YJK memory is clear to start
    memset(Yjk15DirtyR, 0x00, sizeof(Yjk15DirtyR));  // Ensure YJK memory is clear to start
    memset(Yjk15Sig,    0x00, sizeof(Yjk15Sig));     // (and their row cache)
    memset(VDP_Memory,  0x00, sizeof(VDP_Memory));   // Reset Video memory (128K for VDP9938)
    memset(VDP,         0x00, sizeof(VDP));          // Reset the VDP registers for the VDP9938
    memset(VDPStatus,   0x00, sizeof(VDPStatus));    // Reset the VDP Status registers
    memset(OccBuf,      0x00, sizeof(OccBuf));       // Reset the sprite occurrence buffer
    CurrentEpochSaved = 0;                           // Will be immediately incremented to 1 and so not match our cleared OccBuf[]

    // Set VDP type based on DS machine - we can't handle the faster
    if (myConfig.machineType == MACHINE_MSX2P)
    {
        vdp_type = VDP_9958;    // MSX2+ uses V9958
    }
    else
    {
        vdp_type = VDP_9938;    // MSX2 and MSX1 always 9938 (technically MSX1 is 9918 but... masking below good enough)
    }

    if (myConfig.machineType == MACHINE_MSX1)
    {
        VDP[0] = 0x00;                      // Control Bits I:  Graphics Mode 1 (M3... M1,M2 in VDP[1])
        VDP[1] = 0x80;                      // Control Bits II: Force 16K Video Memory (M2,M3 zero)
        VDP[2] = 0x06;                      // Default for pattern table base address
        VDP[3] = 0x80;                      // Default for color table base address
        VDP[4] = 0x00;                      // Default for pattern generator base address
        VDP[5] = 0x36;                      // Default for sprite attribute table base address
        VDP[6] = 0x07;                      // Default for sprite generator table base address
        VDP[7] = 0x00;                      // FG color and BG color both 0x00 to start
    }
    else // MSX2 defaults...
    {
        VDP[0] = 0x00;                      // Graphic mode enabled
        VDP[1] = 0x10;                      // 128K VRAM, IRQ enable, high-res mode
        VDP[2] = 0xFF;                      // Name table for text modes
        VDP[3] = 0xFF;                      // Color table
        VDP[4] = 0xFF;                      // Pattern generator
        VDP[5] = 0xFF;                      // Sprite attribute table
        VDP[6] = 0x00;                      // Sprite generator table
        VDP[7] = 0x00;                      // FG/BG colors
    }

    VDPCtrlLatch=0;                         // Control Latch zero
    VDPDlatch = 0;                          // Data Latch zero
    VAddr = 0x0000;                         // Video Address zero
    FGColor=BGColor=0;                      // Colors zero
    ScrMode=0;                              // Default to Screen 0 for VDP9938
    CurLine=0;                              // Start at line 0
    ChrTab=ColTab=ChrGen=VDP_Memory;        // Character Table/Generator pointing to start of Video Memory
    SprTab=SprGen=VDP_Memory;               // Sprite Table/Generator pointing to start of Video Memory
    VPAGE=VDP_Memory;                       // VPAGE starts off pointing to start of Video Memory
    VPAGE8=VDP_Memory;
    frame_number = 0;                       // Zero frame counter
    drawn_frame_number = 0;                 // Zero frame counter
    msx_irq_pending = 0;                    // No IRQs pending
    overscan_trick = 0;                     // No overscan until we detect it

    ChrTabM = 0x3FFF;                       // Default Mask
    ColTabM = 0x3FFF;                       // Default Mask
    ChrGenM = 0x3FFF;                       // Default Mask
    SprTabM = 0x3FFF;                       // Default Mask

    RefreshLine = RefreshLine0;             // The system ROM will quickly sort this out

    OH = IH = 0;                            // Sprite handling cleared

    // -----------------------------------------------------------------
    // Our background/foreground color table makes computations FAST!
    // Better to build these tables once in fast memory and then index.
    // -----------------------------------------------------------------
    BuildLutTablehh();
    BuildNibbleLUT();
    RebuildPalLUT();
}

// End of file
