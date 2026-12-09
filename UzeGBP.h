#include <avr/io.h>
#include <avr/pgmspace.h>
#include <stdlib.h>
#include <string.h>
#include <uzebox.h>
#include <spiram.h>
#include <petitfatfs/pffconf.h>
#include <petitfatfs/diskio.h>
#include <petitfatfs/pff.h>
#include "data/tiles.inc"


extern u8 ram_tiles[];
extern u8 vram[];
extern u8 mix_buf[];
extern BYTE rcv_spi();
extern volatile u8 mix_bank;
extern u16 joypad1_status_lo,joypad1_status_hi,joypad2_status_lo,joypad2_status_hi;

#define SD_SELECT()	PORTD &= ~(1<<6)
#define SD_DESELECT()	PORTD |= (1<<6)
#define Wait200ns()	asm volatile("lpm\n\tlpm\n\t")

#define BUFFER_SIZE			262
#define CONT_BTN_W			16
#define CONT_BAR_X			40
#define CONT_BAR_W			(13*CONT_BTN_W)
#define CONT_BTN_H			CONT_BTN_W
#define CONT_BAR_Y			0
#define CONT_BAR_H			CONT_BTN_H

#define TILE_CURSOR			129
#define TILE_WIN_TLC			(TILE_CURSOR+1)
#define TILE_WIN_TRC			(TILE_WIN_TLC+1)
#define TILE_WIN_BLC			(TILE_WIN_TRC+3)
#define TILE_WIN_BRC			(TILE_WIN_BLC+1)
#define TILE_WIN_TBAR			(TILE_WIN_TRC+1)
#define TILE_WIN_BBAR			(TILE_WIN_TBAR+1)
#define TILE_WIN_LBAR			(TILE_WIN_BRC+1)
#define TILE_WIN_RBAR			(TILE_WIN_LBAR+1)
#define TILE_WIN_SCRU			(TILE_WIN_RBAR+1)
#define TILE_WIN_SCRD			(TILE_WIN_SCRU+1)

#define DEFAULT_COLOR_MASK		0b00000111

#define PS_LOADED	1
#define PS_PLAYING	2
#define PS_STOP		4
#define PS_PAUSE	8
#define PS_SHUFFLE	16
#define PS_DRAWN	32

#define PTIME_X		(SCREEN_TILES_H-9)
#define PTIME_Y		2

static FATFS fs;
static s16 accum_span[BUFFER_SIZE];
static u8 cony = 2;
static u32 detected_ram;
static u16 oldpad, pad;
static u8 play_state = 0;
static u8 masterVolume = 64;
static u16 total_files;
static u8 dirty_sectors = 0;

static u8 ff_mul = 1;//1x normal, 2x fast-forward

static const u8 bad_masks[] PROGMEM = {
	0,1,2,3,8,9,10,11,16,17,18,19,24,25,26,27,64,65,66,67,72,73,74,75,80,81,82,83,88,89,90,91,
};

#define SAMPLES_PER_FRAME	262UL
#define AUDIO_RATE_HZ		(SAMPLES_PER_FRAME*60u)	//15720 Hz
#define VGM_CACHE_BYTES		32UL
#define VGM_BASE_ADDR		0x000400UL
#define CH_MUTED(c) ( !(c)->enabled || !(c)->dac_en )

#define UZENET_EEPROM_ID0	32
#define UZENET_EEPROM_ID1	(UZENET_EEPROM_ID0+1)

//NR50/NR51 mirrors(mono master volume / pan)
static u8 nr50 = 0x77;
static u8 nr51 = 0xFF;

u8 ptime_min, ptime_sec, ptime_frame;

typedef struct{
	u32 base, size, pos;
	u32 data_off, loop_off, eof_off;
	u32 buf_start;
	u16 buf_len;
	u8 buf[VGM_CACHE_BYTES];
}VgmCache;

typedef struct{
	u32 base, size, pos;
	u8 seq_open;
}VgmSeq;
static VgmSeq vgs;

typedef struct{
	u32 phaseAcc, phaseStep;//16.16
	u8 vol, envPeriod, envAdd, envTimer;
	u16 length; u8 lengthEnabled;

	//sweep(CH1)
	u8 sweepPeriod, sweepShift, sweepNeg, sweepTimer;
	u16 sweep_shadowN;

	u16 curN;

	//square duty (CH1/CH2)
	u8 duty, duty_mask;

	//wave(CH3)
	u8 waveRam[32];
	u8 waveVolShift;

	//noise(CH4)
	u16 lfsr;
	u16 noiseTimer;
	u16 noiseTimerPeriod;
	u8  noiseDivRatio, clockShift, short_mode;

	u8 dac_en, enabled;
}GBChannel;


static VgmCache vgmC;
static u32 vgm_size = 0;

static GBChannel ch1, ch2, ch3, ch4;
static u8 regs[0x40];	//mirror of 0x10..0x3F

//static u8 nr50 = 0x77, nr51 = 0xFF;   //mirrors
static u8 w_sq1 = 16, w_sq2 = 16, w_wv = 16, w_ns = 16;

#define HPF_SHIFT  12   //2^-12 pole (~0.99976)

static u16 seq_acc = 0;
static u8 seq_step = 0;

static u32 vgmDataStart = 0;
static u16 vgm_samples_to_event = 0;
static u8 GB_PLAYING = 0;
static u8 GB_LOOPING = 0;

static s16 hpf_y1=0,hpf_x1=0;	//HPF optional

static volatile u8 vgm_ready = 0;
static u8 vgmSeekedToData = 0;

static u32 vgmLoopOfs	= 0;
static u32 vgm_wait_44k	= 0;	//pending time in 44.1k "samples"
static u8  vgmEnded	= 0;

static const u8 kDutyMask[4] = { 0x01, 0x03, 0x0F, 0xFC };

static void Intro();
static inline void update_dmg();

static u8 start_vgm(u8 looping);
static void stop_vgm();
static void gb_reset_state();


u16 seeks_per_frame = 0;
//static inline void vgm_cache_init(u32 base_addr, u32 file_size);
static inline void vgm_seek(u32 abs_off);
static inline s32 vgm_getc();
static inline u16 vgm_get16le();
static inline u32 vgm_get32le();
static inline void vgm_skip(u32 n);
static inline void vgm_feed_until_wait();
static u16  vgm_get_wait_as_audio_samples();

static FRESULT load_vgm(u8 reload);

static inline u32 step_from_hz(u32 hz);
static inline u32 calcStep_sq_fromN(u16 N);
static inline u32 calcStep_wv_fromN(u16 N);
static inline u16 noise_timer_from_nr43(u8 r, u8 s);

static s16 genSquare(GBChannel *c);
static s16 genWave(GBChannel *c);
static s16 genNoise(GBChannel *c);

static inline s8 soft_clip_s8(s16 x);

static void gb_seq_tick();
static void applyRegister(u8 r, u8 v);

static inline u8 ch3_wave_locked();
static inline u8 ch3_wave_locked(){//wave RAM is locked while CH3 is enabled and its DAC is on
	return 0;//(u8)(ch3.enabled && ch3.dac_en);
}

static inline void recalc_channel_weights();

static void InputDeviceHandler();
static void UpdateCursor(u8 ylimit);
static void PlayerInterface();

static void DrawWindow(u8 x, u8 y, u8 w, u8 h, const char *title, const char *lb, const char *rb);
static void UMPrintChar(u8 x, u8 y, char c);
static void UMPrint(u8 x, u8 y, const char *s);
static void UMPrintRam(u8 x, u8 y, char *s);
static u8 ButtonHit(u8 x, u8 y, u8 w, u8 h);
static void PrintSongTitle(u8 x, u8 y, u8 len);

static void LoadPreferences();
static void SavePreferences();

static u8 IsRootDir();
static void PreviousDir();
static void NextDir(char *s);
static u8 LoadDirData(u8 entry);
static void FileSelectWindow();

static void SpiRamWriteStringEntryFlash(u32 pos, const char *s);
static void SpiRamWriteStringEntry(u32 pos, char prefix, char *s);
static u16 SpiRamStringLen(u32 pos);
static u8 SpiRamPrintString(u8 x, u8 y, u32 pos, u8 invert, u8 fill);
static void SpiRamCopyStringNoBuffer(u32 dst, u32 src, u8 max);

static void SilenceBuffer();
static void UpdateCurrentTitleFromLoadedVGM(void);
#define SONG_TITLE_VISIBLE_CHARS PLAYER_TITLE_COLUMNS
