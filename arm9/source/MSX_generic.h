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
#ifndef _MSX_GENERIC_H_
#define _MSX_GENERIC_H_

#include "Hachibitto.h"
#include "msx_music.h"
#include "cpu/z80/Z80_interface.h"
#include "cpu/vdp9938/vdp9938.h"
#include "cpu/ay38910/AY38910.h"
#include "cpu/scc/SCC.h"

#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)

#define MAX_CONFIGS                 2048
#define CONFIG_VER                  0x0016

#define MSXROM                      0x01
#define DIRECTORY                   0x02

#define ID_SHM_CANCEL               0x00
#define ID_SHM_YES                  0x01
#define ID_SHM_NO                   0x02

#define DPAD_NORMAL                 0
#define DPAD_DIAGONALS              1
#define DPAD_ARKANOID               2
#define DPAD_SLIDE_N_GLIDE          3

#define OVL_FULLKBD                 0
#define OVL_ALPHAKBD                1

typedef struct {
  char szName[MAX_FILE_NAME_LEN+1];
  u8 uType;
  u32 uCrc;
} FI_MSX;

struct __attribute__((__packed__)) GlobalConfig_t
{
    u16 config_ver;
    u32 bios_checksums;
    char szLastRom[MAX_FILE_NAME_LEN+1];
    char szLastPath[MAX_FILE_NAME_LEN+1];
    char reserved1[MAX_FILE_NAME_LEN+1];
    char reserved2[MAX_FILE_NAME_LEN+1];
    u8  showFPS;
    u8  bShowInstructions;
    u8  bDiskSounds;
    u8  bShowPSG;
    u8  global_3;
    u8  global_4;
    u8  global_5;
    u8  global_6;
    u8  global_7;
    u8  debugger;
    u32 config_checksum;
};

struct __attribute__((__packed__)) Config_t
{
    u32 game_crc;
    u8  keymap[12];
    u8  msxMapper;
    u8  machineType;
    u8  autoFire;
    u8  keyboard;
    u8  maxSprites;
    u8  dpad;
    u8  expansion;
    u8  yOffset;
    u8  cpuBoost;
    u8  splitRefresh;
    u8  scaleScreen;
    u8  borderMask;
    u8  frameSkip;
    u8  ymScale;
    u8  overscan;
    u8  yjkTrueColor;
    u8  reserved2;
    u8  reserved3;
    u8  reserved4;
    u8  reserved5;
    u8  reserved6;
    u8  reserved7;
};

#define COMPRESS_BUFFER ((u8 *)(ROM_Memory + (MAX_CART_SIZE_KB * 1024) - (256 * 1024)))   // We use the back-end 256K of the ROM buffer for compression

#define NORAM                       0xFF    // When reading IO that is unmapped... we just return 0xFF

#define MACHINE_MSX2P               0x00    // Standard MSX2+ slot layout (slot 3 expanded with RAM in slot 3-3)
#define MACHINE_MSX2                0x01    // Standard MSX2 slot layout (slot 3 expanded with RAM in slot 3-3)
#define MACHINE_MSX1                0x02    // Standard MSX1 slot layout (nothing expanded, RAM in Slot 2)

#define EXP_NONE                    0       // No special expansion
#define EXP_FM_PAC                  1       // FM PAC / MSX-MUSIC
#define EXP_SCC_PLUS                2       // SCC-I / SCC+
#define EXP_2XPSG                   3       // 2x PSG Mode
#define EXP_BEEPER                  4       // Beeper Active (yeah, not really an expansion but...)
#define EXP_MEGARAM                 5       // MegaRAM SCC 512K/1MB

#define FS_NONE                     0       // No Frame Skip
#define FS_LIGHT                    1       // Light Frame Skip
#define FS_HEAVY                    2       // Aggressive Frame Skip

#define YM_BAL_LOW                  0       // Low YM volume mix
#define YM_BAL_MED                  1       // Medium YM volume mix
#define YM_BAL_HIGH                 2       // High YM volume mix
#define YM_BAL_MAX                  3       // Max (normal) YM volume mix

#define VDP_9938                    0       // For the status feedback - DS-Lite will report as V9938
#define VDP_9958                    4       // but the DSi or above will report as V9958

extern struct Config_t       myConfig;
extern struct GlobalConfig_t myGlobalConfig;

extern u8 special_memory_access;                // 0x00 if no special access, otherwise one or more of the SPEC_MEM_xxx below

#define SPEC_MEM_SUBSLOT_ACTIVE     0x01        // Allows read/write to special SubSlot register at 0xFFFF
#define SPEC_MEM_SCC_ENABLED        0x02        // SCC is enabled and requires memory traps
#define SPEC_MEM_SCC_PLUS_ENABLED   0x04        // SCC+ is enabled and requires memory traps
#define SPEC_MEM_SUPERLR_ACTIVE     0x08        // Super Lode Runner traps on writes to 0x0000 even if the cart isn't mapped in!
#define SPEC_MEM_DISK_CONTROLLER    0x10        // Standard Memory-Mapped Disk Controller active in Page 1

extern u8 last_special_key;
extern u8 last_special_key_dampen;
extern u16 msx_init;
extern u16 msx_basic;
extern u8 skip_render;
extern u16 timingFrames;
extern s8 temp_offset;
extern u8 render_blended;

extern FI_MSX files[MAX_FILES];
extern int ucGameAct;
extern int ucGameChoice;

extern u8 msx_caps_lock;
extern u8 msx_kana_lock;
extern u8 mirror_ram_bank[4];

extern u8 zanac_glitch_patch;
extern u8 dix_patch;
extern u8 vdp_type;

// Mapper Types
#define GUESS           0
#define MIRRORED        1
#define KON8            2
#define ASC8            3
#define SCC8            4
#define ASC16           5
#define GENERIC_8K      6
#define GENERIC_16K     7
#define ASC8SRAM8       8
#define ASC8SRAM2       9
#define ASC16SRAM2      10
#define ASC16SRAM8      11
#define AT0K            12
#define AT4K            13
#define AT8K            14
#define LIN64           15
#define PAGE2           16
#define ROM_NORMAL      17
#define ASC16X          18
#define NEO8            19
#define NEO16           20
#define XBLAM           21  // Not one of the general mappers a user can pick
#define SUPERLR         22  // Not one of the general mappers a user can pick
#define XEVIOUS         23  // Not one of the general mappers a user can pick
#define RTYPE           24  // Not one of the general mappers a user can pick
#define GAME_MASTER2    25  // Not one of the general mappers a user can pick
#define MAJUT           26  // Not one of the general mappers a user can pick
#define NAMCO           27  // Not one of the general mappers a user can pick
#define WIZARDRY        28  // Not one of the general mappers a user can pick
#define KOEISRAM32      29  // Not one of the general mappers a user can pick
#define MANBOW2         30  // Not one of the general mappers a user can pick
#define HAMARAJANIGHT   31  // Not one of the general mappers a user can pick
#define RBSC_FLASH      32  // Not one of the general mappers a user can pick
#define MATRACOMP       33  // Not one of the general mappers a user can pick
#define MSXDOS2         34  // Not one of the general mappers a user can pick
#define MSXWRITE2       35  // Not one of the general mappers a user can pick
#define MEGA_SCC        36  // For our special MEGARAM SCC 'Cart'
#define FMPAC_SRAM      37  // For our special FM-PAC 'Cart'
#define SCCPLUS_RAM     38  // For our special SCC+ 'Cart'
#define END_MAPPERS     39

#define MAX_GUESS_MAPPER 8   // The highest guess we can guess when examining ROM data

extern u32 MAX_RAM_SIZE_KB;
extern u32 MAX_CART_SIZE_KB;        // This one is variable in size
#define    MAX_DISK_SIZE_KB 720     // This one is fixed in size

#define MAX_CART_DS_LITE_KB 1024    // No more than 1024K normally, but we cheat and steal a bit of DISK space on the DS-Lite

extern u8 *ROM_Memory;
extern u8 *DISK_Memory;
extern u8 *RAM_Memory;
extern u8 SRAM_Memory[0x8000];
extern u8 *SCC_Memory;
extern u8 *KanjiFontBuffer;
extern u8 Unmapped_Memory[0x2000];

#define KOEI_SRAM_Memory (RAM_Memory + (MAX_RAM_SIZE_KB*1024) - (32*1024))

extern const unsigned char MSXBios_MSX2P[0x8000];
extern const unsigned char MSXBios_SUB2P[0x4000];
extern const unsigned char MSXBios_MSX1[0x8000];
extern const unsigned char MSXBios_DISK[0x4000];
extern const unsigned char MSXBios_FMPAC[0x4000];
extern const unsigned char MSXBios_KANJI[0x8000];
extern const unsigned char MSXBios_MSX2[0x8000];
extern const unsigned char MSXBios_EXT2[0x4000];

extern u8 system_status_f4;
extern u32 KanjiAdr[2];

typedef struct
{
    uint16_t current_position;    // host position, 0..300 or so
    uint8_t  button_pressed;

    uint16_t shift_register;     // 9-bit value

    uint8_t last_pin6_state;
    uint8_t last_pin8_state;
} ArkanoidPaddle;

extern ArkanoidPaddle myPaddle;

#define ASCII16X_CFI_SIZE                 0x90
#define ASCII16X_CFI_BYTE(offset)         ((offset) * 2)
#define ASCII16X_COMMAND_ADDRESS(address) ((address) & 0x0FFE)

extern u8 bCartInPage[4];
extern u8 bRAMInPage[4];
extern u8 *MSXCartPtr[2][8];
extern u8 *MSXRamPtr[8];
extern u8 *MemoryMap[8];
extern u8  sccplus_page[4];
extern u8  sccplus_mode;
extern AY38910 myAY;
extern AY38910 myAY2;
extern SCC     mySCC;
extern YM      myYM;
extern u8 msx_scc_enable;
extern u8 JoyMode;
extern u8 bClickRemoveNeeded;
extern u32 JoyState;
extern u8 Port_PPI_A;
extern u8 Port_PPI_B;
extern u8 Port_PPI_C;
extern u8 port_40, port_41;
extern void ProcessBufferedKeys(void);
extern u8 BufferedKeys[32];
extern u8 BufferedKeysWriteIdx;
extern u8 BufferedKeysReadIdx;
extern u8 key_shift;
extern u8 key_ctrl;
extern u8 key_kana;
extern u8 key_graph;
extern u8 msx_scc_capable_game;
extern u8 msx_music_capable_game;
extern u8 msx_subslot;
extern u8 XPalReal0;
extern u8 ALatch;
extern u32 frame_number;
extern u8 CurrentEpochSaved;
extern u8 msx_irq_pending;
extern u8 palette_latch;
extern u8 OccBuf[320];
extern u16 beeperFreq;
extern u8 zoom_screen;
extern u8 keyMapType;
extern u8 bMainMenuActive;
extern u16 NEO8_bank[6];
extern u16 NEO16_bank[3];
extern u8 ascii16xFlashCmdState[3];
extern u8 ascii16xFlashReadMode[3];
extern u8 ascii16xCfiBackup[3][ASCII16X_CFI_SIZE];
extern u8 sccFlashCommandState[2];
extern u8 last_emulation_mode;
extern u8 matra_previous_blocks[4];
extern u8 matra_comp_offset;
extern u32 msx_music_writes;

// --------------------------------------------------
// Some CPU and VDP and SGM stuff that we need
// --------------------------------------------------
extern void Loop9938(void);
extern void msxUpdateScreen(void);
extern void LoadFileAndComputeCRC(u8 media_id);
extern void msxLoadState();
extern void msxSaveState();
extern void msxWipeRAM(void);
extern void msx_reset(void);
extern void msx_restore_bios(void);
extern void BufferKey(u8 key);
extern void BufferKeys(char *str);
extern void MSX_InitialMemoryLayout(void);
extern void msxSaveSRAM(void);
extern void msxLoadSRAM(void);
extern void Z80_Interface_Reset(void);
extern void LoadFavorites(void);
extern void preserveCompressedMem(void);
extern void restoreCompressedMem(void);
extern void HandleSCCPlusModeRegister(u8 value);
extern void SCC_LegacyWrite(u8 value, u16 address);
extern void BuildScreen8ColorMap(void);
extern void allocateCompressedMem(void);
extern void restoreCompressedMem(void);
extern void LoadConfigDatabase(void);
extern void HachibittoFindFiles(u8 media_id);
extern void HachibittoMainMenu(void);
extern void DSPrint(int iX,int iY,int iScr,char *szMessage);
extern void DSPrint_fps(u16 fps);
extern void HachibittoChangeKeymap(void);
extern void HachibittoGameOptions(bool);
extern void FadeToColor(unsigned char ucSens, unsigned short ucBG, unsigned char ucScr, unsigned char valEnd, unsigned char uWait);
extern void DisplayFileNames(void);
extern u32  ReadFileCarefully(char *filename, u8 *buf, u32 buf_size, u32 buf_offset, u32 *crc);
extern u8   HachibittoChooseFile(u8 media_id, u8 allow_dir_change);
extern u8   showMessage(char *szCh1, char *szCh2);
extern u32  LoopZ80(void);
extern u8   RomDB_Lookup(u8 media_id);
extern void msxInit(void);
extern void SaveConfig(bool bShow);
extern void ShowRandomPreviewSnaps(void);
extern void IndirectRegWrite9938(u8 Value);
extern void EnsureSaveDirectory(void);
extern void intro_logo(void);
extern void UpperScreenMainMenu(void);
extern void update_arkanoid_paddle_position(u8 clockwise, u8 speed);
extern void ayPortBOutHandler(u8 value);
extern void MsxSaveFlash(void);
extern void MsxRestoreFlash(void);
extern void UpdateSpecialPages();

#endif
