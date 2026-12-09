#include "UzeGBP.h"
#include "player_config.h"
#include "player_common/player_network_adapter.h"
#include "player_common/vgm_metadata.h"
#include "player_common/title_scroll.h"

static u8 song_title_len, song_title_scroll, song_title_hold, song_title_tick;
static u8 TitleReadByte(u32 address){
    return SpiRamReadU8((u8)(address >> 16), (u16)address);
}


static void SilenceBuffer(){
	for(u16 i=0; i<262*2; i++)
		mix_buf[i] = 0x80;
}

static inline void vgm_stream_open(u32 base_addr, u32 file_size, u32 start_off){
	vgs.base = base_addr;
	vgs.size = file_size;
	vgs.pos  = (start_off <= file_size) ? start_off : file_size;

	vgs.seq_open = 0;

	if(vgs.pos < vgs.size){
		u32 phys = vgs.base + vgs.pos;
		SpiRamSeqReadStart((u8)(phys>>16),(u16)(phys&0xFFFF));
		vgs.seq_open = 1;
	}
}

static inline void vgm_disown_seq(){
	if(vgs.seq_open){
		SpiRamSeqReadEnd();
		vgs.seq_open = 0;
	}
}

static inline void vgm_stream_close(){
	if(vgs.seq_open){
		SpiRamSeqReadEnd();
		vgs.seq_open = 0;
	}
}

static inline void vgm_seek(u32 abs_off){
	if(abs_off > vgs.size){
		abs_off = vgs.size;
	}

	/* at true EOF: ensure no active sequence */
	if(abs_off == vgs.size){
		if(vgs.seq_open){
			SpiRamSeqReadEnd();
			vgs.seq_open = 0;
		}
		vgs.pos = abs_off;
		return;
	}

	/* restart contiguous read at new location */
	if(vgs.seq_open){
		SpiRamSeqReadEnd();
	}

	u32 phys = vgs.base + abs_off;
	SpiRamSeqReadStart((u8)(phys>>16),(u16)(phys&0xFFFF));
	seeks_per_frame++;
	vgs.seq_open = 1;
	vgs.pos = abs_off;
}

static inline s32 vgm_getc(){
	if(vgs.pos >= vgs.size){
		return -1;
	}

	if(!vgs.seq_open){
		u32 phys = vgs.base + vgs.pos;
		SpiRamSeqReadStart((u8)(phys>>16),(u16)(phys&0xFFFF));
		vgs.seq_open = 1;
	}

	u8 b = SpiRamSeqReadU8();
	vgs.pos++;
	return (s32)b;
}

static inline void vgm_skip(u32 n){
	/* small skips just consume bytes (honors EOF correctly) */
	if(n <= 8 && vgs.seq_open){
		while(n--){
			if(vgm_getc() < 0){
				break;
			}
		}
	}else{
		/* allow skip to land exactly at EOF */
		u32 dst = vgs.pos + n;
		if(dst > vgs.size){
			dst = vgs.size;
		}
		vgm_seek(dst);
	}
}



static inline u16 vgm_get16le(){
	u16 lo = (u16)vgm_getc();
	return (u16)(lo | ((u16)vgm_getc() << 8));
}


static inline u32 vgm_get32le(){
	u32 b0 = (u32)vgm_getc();
	u32 b1 = (u32)vgm_getc();
	u32 b2 = (u32)vgm_getc();
	u32 b3 = (u32)vgm_getc();
	return b0 | (b1<<8) | (b2<<16) | (b3<<24);
}


static inline u32 step_from_hz(u32 hz){ //16.16 per output sample
	return (u32)((((uint64_t)hz<<16) + (AUDIO_RATE_HZ/2)) / AUDIO_RATE_HZ);
}

//CH1/2: f = 131072 / (2048 - N)
static inline u32 calcStep_sq_fromN(u16 N){
	if(N >= 2048)
		return 0;
	u32 f = 131072u / (2048u - N);
	return step_from_hz(f);
}

//CH3: f = 65536 / (2048 - N)
static inline u32 calcStep_wv_fromN(u16 N){
	if(N >= 2048)
		return 0;
	u32 f = 65536u / (2048u - N);
	return step_from_hz(f);
}

//NR43 to integer sample timer at AUDIO_RATE_HZ
static inline u16 noise_timer_from_nr43(u8 r, u8 s){
	//524288 Hz / r / 2^(s+1), with r==0 meaning 0.5
	u32 f_num = (r == 0) ? 1048576u : 524288u;
	u32 f_den = (r == 0) ? 1u : (u32)r;

	u8 shift = (u8)(s + 1);
	if(shift < 31)
		f_num >>= shift;
	else
		f_num = 0;

	if(f_den == 0 || f_num == 0)
		return 1;
	u32 f = f_num / f_den;	//Hz
	if(f == 0)
		return 1;
	u32 per = (AUDIO_RATE_HZ + f/2) / f;	//samples per LFSR toggle
	return (per == 0) ? 1 : (u16)per;
}


static inline s16 genSquare(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;
	c->phaseAcc += c->phaseStep;
	u8 ph  = (u8)((c->phaseAcc >> 13) & 7);
	u8 bit = (u8)((c->duty_mask >> ph) & 1);
	int lvl = (int)(bit * 2 * c->vol) - 15;
	return (s16)lvl;
}


static inline s16 genWave(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;
	c->phaseAcc += c->phaseStep;
	u8 idx  = (u8)((c->phaseAcc >> 11) & 0x1F);	//32 steps
	u8 code = (u8)(c->waveVolShift & 3);	//0=mute,1=100,2=50,3=25
	int val = (int)((c->waveRam[idx] & 0x0F) * 2);	//0..30
	if(code == 0)
		val = 0;
	else if(code > 1)
		val >>= (code - 1);
	return (s16)(val - 15);
}


static inline s16 genNoise(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;

	if(--c->noiseTimer == 0){
		c->noiseTimer = c->noiseTimerPeriod; //<— no recompute here
		u16 val = c->lfsr;
		u16 shifted = (u16)(val >> 1);
		u16 xor_out = (u16)((val ^ shifted) & 1);
		u16 wide = (u16)(shifted | (xor_out << 14));
		if(c->short_mode)
			wide = (u16)((wide & ~(1u<<6)) | (xor_out << 6));
		c->lfsr = wide;
	}
	int v = ((c->lfsr & 1) ? (2 * c->vol) : 0);
	return (s16)(v - 15);
}


static inline s8 soft_clip_s8(s16 x){
	if(x > 127)
		x = 127;
	if(x < -128)
		x = -128;
	return (s8)x;
}


static inline u16 vgm_get_wait_as_audio_samples(){
	while(vgm_wait_44k == 0 && !vgmEnded){
		break;
	}

	if(vgm_wait_44k == 0)
		return 0;

	u32 n44 = vgm_wait_44k;
	vgm_wait_44k = 0;
	u32 s = (u32)((((uint64_t)n44) * (uint32_t)AUDIO_RATE_HZ + 44100/2) / 44100);
	if(s == 0)
		s = 1;
	return (u16)s;
}


//parse until we produce a wait in vgm_wait_44k or hit end/loop
static inline void vgm_feed_until_wait(){
	s16 ops_budget = 2048;

	while(vgm_wait_44k == 0 && ops_budget-- > 0){
		s16 sop = (int)vgm_getc();
		if(sop < 0){
			vgmEnded = 1;
			return;
		}
		u8 op = (u8)sop;

		//end/loop
		if(op == 0x66){
			if(vgmLoopOfs){
				vgm_seek(vgmLoopOfs);
				vgm_wait_44k = 1;  //force progress
				return;
			}
			vgmEnded = 1;
			return;
		}

		//Waits
		if(op == 0x61){
			vgm_wait_44k += vgm_get16le();
			return;
		}
		if(op == 0x62){
			vgm_wait_44k += 735; //1/60
			return;
		}
		if(op == 0x63){
			vgm_wait_44k += 882; //1/50
			return;
		}
		if((op & 0xF0) == 0x70){
			vgm_wait_44k += (op & 0x0F) + 1;
			return;
		}

		//DMG write
		if(op == 0xB3){
			u8 reg = vgm_getc();
			u8 val = vgm_getc();

			u8 r = reg;
			if(r <= 0x2F)
				r = (u8)(r + 0x10);	//0x00..2F -> 0x10..3F
			if(r < 0x10 || r > 0x3F)
				continue;
			if(r == 0x15 || r == 0x1F)
				continue;
			if(r >= 0x27 && r <= 0x2F)
				continue;	//gaps

			if(r == 0x26){
				applyRegister(r, (u8)(val & 0x80)); //only master bit
				continue;
			}
			if(r == 0x24 || r == 0x25){
				applyRegister(r, val);
				continue;
			}
			if(r >= 0x30 && r <= 0x3F && ch3_wave_locked())
				continue;

			applyRegister(r, val);
			continue;
		}

		//Data block
		if(op == 0x67){
			if(vgm_getc() != 0x66)
				continue;

			u8  type = vgm_getc();
			u32 len  = vgm_get32le();
			if(len > (1UL<<27)){
				vgmEnded = 1;
				return;
			}

			if(type == 0xC0 && len >= 16){
				for(u8 n=0; n<16; n++){
					u8 b = vgm_getc();
					if(!ch3_wave_locked()){
						u8 i = (u8)(n<<1);
						ch3.waveRam[i+0] = (u8)((b>>4)&0x0F);
						ch3.waveRam[i+1] = (u8)(b & 0x0F);
						regs[0x30+n] = b;
					}
				}
				if(len > 16)
					vgm_skip(len - 16);
				continue;
			}else{
				vgm_skip(len);
				continue;
			}
		}

		//PCM seek (unused here)
		if(op == 0xE0){
			(void)vgm_get32le();
			continue;
		}

		//others -> ignore
	}

	if(vgm_wait_44k == 0){
		vgm_wait_44k = 1;
	}
}


static inline void vgm_feed_until_wait_at_least(uint32_t want44){
	int ops_budget = 16384;

	while(vgm_wait_44k < want44 && ops_budget-- > 0 && !vgmEnded){
		int sop = (int)vgm_getc();
		if(sop < 0){
			vgmEnded = 1;
			break;
		}
		uint8_t op = (uint8_t)sop;

		//end/loop
		if(op == 0x66){
			if(vgmLoopOfs){
				vgm_seek(vgmLoopOfs);
				vgm_wait_44k += 1;  //force progress
				continue;
			}
			vgmEnded = 1;
			break;
		}

		//Waits (accumulate; don't return on first one)
		if(op == 0x61){
			vgm_wait_44k += vgm_get16le();
			continue;
		}
		if(op == 0x62){
			vgm_wait_44k += 735;
			continue;
		}
		if(op == 0x63){
			vgm_wait_44k += 882;
			continue;
		}
		if((op & 0xF0) == 0x70){
			vgm_wait_44k += (op & 0x0F) + 1;
			continue;
		}

		//DMG write
		if(op == 0xB3){
			uint8_t reg = (uint8_t)vgm_getc();
			uint8_t val = (uint8_t)vgm_getc();

			uint8_t r = reg;
			if(r <= 0x2F)
				r = (uint8_t)(r + 0x10);
			if(r < 0x10 || r > 0x3F)
				continue;
			if((r & 0x0F) == 0x05)
				continue;
			if(r >= 0x27 && r <= 0x2F)
				continue;

			if(r == 0x26){
				applyRegister(r, (uint8_t)(val & 0x80));
				continue;
			}
			if(r == 0x24 || r == 0x25){
				applyRegister(r, val);
				continue;
			}
			applyRegister(r, val);
			continue;
		}

		//Data block
		if(op == 0x67){
			if(vgm_getc() != 0x66)
				continue;

			uint8_t  type = (uint8_t)vgm_getc();
			uint32_t len  = vgm_get32le();
			if(len > (1UL<<27)){
				vgmEnded = 1;
				break;
			}

			if(type == 0xC0 && len >= 16){
				for(uint8_t n=0; n<16; n++){
					uint8_t b = (uint8_t)vgm_getc();
					uint8_t i = (uint8_t)(n << 1);
					ch3.waveRam[i+0] = (uint8_t)((b >> 4) & 0x0F);
					ch3.waveRam[i+1] = (uint8_t)(b & 0x0F);
					regs[0x30 + n]   = b;
				}
				if(len > 16)
					vgm_skip(len - 16);
			}else{
				vgm_skip(len);
			}
			continue;
		}

		if(op == 0xE0){
			(void)vgm_get32le(); //seek hint (ignored)
			continue;
		}
	}

	if(vgm_wait_44k < want44 && ops_budget <= 0)
		vgm_wait_44k += 1;
}


static void applyRegister(u8 r, u8 v){
	if(!(r >= 0x30 && r <= 0x3F))
		regs[r] = v;

	switch(r){
	//---- CH1 (0x10..0x14)
	case 0x10: //NR10 sweep
		ch1.sweepPeriod = (v >> 4) & 7;
		ch1.sweepNeg    = (v & 0x08) != 0;
		ch1.sweepShift  = (v & 7);
		ch1.sweepTimer  = ch1.sweepPeriod ? ch1.sweepPeriod : 8;
		break;

	case 0x11: //NR11
		ch1.duty   = (v >> 6) & 3;
		ch1.duty_mask = kDutyMask[ch1.duty];  //<—
		ch1.length = 64 - (v & 0x3F);
		if(!ch1.length)
			ch1.length = 64;
		break;

	case 0x12: //NR12 envelope + DAC
		ch1.envPeriod =  v & 7;
		ch1.envAdd    = (v & 0x08) != 0;
		ch1.vol       = (v >> 4) & 15;
		ch1.dac_en    = ((v & 0xF8) != 0);
		ch1.envTimer  = ch1.envPeriod;
		if(!ch1.dac_en)
			ch1.enabled = 0;
		break;

	case 0x13: //NR13 lo
		ch1.curN      = (u16)(((regs[0x14] & 7) << 8) | v);
		ch1.phaseStep = calcStep_sq_fromN(ch1.curN);
		break;

	case 0x14: { //NR14 hi + trigger
		ch1.lengthEnabled = (v & 0x40) != 0;
		ch1.curN          = (u16)(((v & 7) << 8) | regs[0x13]);
		ch1.phaseStep     = calcStep_sq_fromN(ch1.curN);
		if(v & 0x80){
			ch1.enabled  = ch1.dac_en;
			if(!ch1.length)
				ch1.length = 64;
			ch1.phaseAcc = 0;
			ch1.vol      = (regs[0x12] >> 4) & 15;
			ch1.envTimer = ch1.envPeriod;

			ch1.sweep_shadowN = ch1.curN;
			ch1.sweepTimer    = ch1.sweepPeriod ? ch1.sweepPeriod : 8;

			if(ch1.sweepShift && ch1.sweepPeriod){
				u16 N = ch1.sweep_shadowN;
				u16 d = (u16)(N >> ch1.sweepShift);
				u32 t = ch1.sweepNeg ? ((N > d) ? (u32)(N - d) : 2048u)
				                      : (u32)N + (u32)d;
				if(t >= 2048u)
					ch1.enabled = 0;
			}
		}
	} break;

	//---- CH2 (0x16..0x19)
	case 0x16: //NR21
		ch2.duty   = (v >> 6) & 3;
		ch2.duty_mask = kDutyMask[ch2.duty];  //<—
		ch2.length = 64 - (v & 0x3F);
		if(!ch2.length)
			ch2.length = 64;
		break;

	case 0x17: //NR22 envelope + DAC
		ch2.envPeriod =  v & 7;
		ch2.envAdd    = (v & 0x08) != 0;
		ch2.vol       = (v >> 4) & 15;
		ch2.dac_en    = ((v & 0xF8) != 0);
		ch2.envTimer  = ch2.envPeriod;
		if(!ch2.dac_en)
			ch2.enabled = 0;
		break;

	case 0x18: //NR23 lo
		ch2.curN      = (u16)(((regs[0x19] & 7) << 8) | v);
		ch2.phaseStep = calcStep_sq_fromN(ch2.curN);
		break;

	case 0x19: { //NR24 hi + trigger
		ch2.lengthEnabled = (v & 0x40) != 0;
		ch2.curN          = (u16)(((v & 7) << 8) | regs[0x18]);
		ch2.phaseStep     = calcStep_sq_fromN(ch2.curN);
		if(v & 0x80){
			ch2.enabled  = ch2.dac_en;
			if(!ch2.length)
				ch2.length = 64;
			ch2.phaseAcc = 0;
			ch2.vol      = (regs[0x17] >> 4) & 15;
			ch2.envTimer = ch2.envPeriod;
		}
	} break;

	//---- CH3 (0x1A..0x1E)
	case 0x1A: //NR30 DAC enable
		ch3.dac_en = (v & 0x80) != 0;
		if(!ch3.dac_en)
			ch3.enabled = 0;
		break;

	case 0x1B: //NR31 length
		ch3.length = (u16)(256u - v);
		if(!ch3.length)
			ch3.length = 256u;
		break;

	case 0x1C: //NR32 volume code
		ch3.waveVolShift = (v >> 5) & 3;
		break;

	case 0x1D: { //NR33 lo
		u16 N = (u16)(((regs[0x1E] & 7) << 8) | v);
		ch3.phaseStep = calcStep_wv_fromN(N);
	} break;

	case 0x1E: { //NR34 hi + trigger
		u16 N = (u16)(((v & 7) << 8) | regs[0x1D]);
		ch3.phaseStep     = calcStep_wv_fromN(N);
		ch3.lengthEnabled = (v & 0x40) != 0;
		if(v & 0x80){
			ch3.enabled  = ch3.dac_en;
			if(!ch3.length)
				ch3.length = 256u;
			ch3.phaseAcc = 0;
		}
	} break;

	//---- CH4 (0x20..0x23)
	case 0x20: //NR41 length
		ch4.length = 64 - (v & 0x3F);
		if(!ch4.length)
			ch4.length = 64;
		break;

	case 0x21: //NR42 envelope + DAC
		ch4.envPeriod =  v & 7;
		ch4.envAdd    = (v & 0x08) != 0;
		ch4.vol       = (v >> 4) & 15;
		ch4.dac_en    = ((v & 0xF8) != 0);
		ch4.envTimer  = ch4.envPeriod;
		if(!ch4.dac_en)
			ch4.enabled = 0;
		break;

	case 0x22: //NR43 noise params
		ch4.noiseDivRatio   = (u8)(v & 7);         //r
		ch4.short_mode      = (u8)((v & 0x08) != 0);  //7-bit mode
		ch4.clockShift      = (u8)((v >> 4) & 0x0F);  //s
		ch4.noiseTimerPeriod= noise_timer_from_nr43(ch4.noiseDivRatio, ch4.clockShift);
		ch4.noiseTimer      = ch4.noiseTimerPeriod;
		break;

	case 0x23: //NR44 trigger / length enable
		ch4.lengthEnabled = (v & 0x40) != 0;
		if(v & 0x80){
			ch4.enabled  = ch4.dac_en;
			if(!ch4.length)
				ch4.length = 64;
			ch4.lfsr     = 0x7FFF;
			ch4.envTimer = ch4.envPeriod;
			ch4.noiseTimer = ch4.noiseTimerPeriod; //<— reuse
		}
		break;

	//---- Mixer / power (0x24..0x26)
	case 0x24:
		nr50 = v;
		recalc_channel_weights();
		break;

	case 0x25:
		nr51 = v;
		recalc_channel_weights();
		break;

	case 0x26: //NR52 power
		if((v & 0x80) == 0){
			ch1.enabled=ch1.dac_en=0;
			ch2.enabled=ch2.dac_en=0;
			ch3.enabled=ch3.dac_en=0;
			ch4.enabled=ch4.dac_en=0;
		}
		break;

	//---- Wave RAM (0x30..0x3F)
	case 0x30 ... 0x3F: {
		u8 i = (u8)((r - 0x30) << 1);
		ch3.waveRam[i+0] = (u8)((v >> 4) & 0x0F);
		ch3.waveRam[i+1] = (u8)(v & 0x0F);
		regs[r] = v;
	} break;

	default:
		break;
	}
}


static void gb_seq_tick(){
	//256 Hz: length (steps 0,2,4,6)
	if(!(seq_step & 1)){
		if(ch1.lengthEnabled && ch1.length && --ch1.length == 0)
			ch1.enabled = 0;
		if(ch2.lengthEnabled && ch2.length && --ch2.length == 0)
			ch2.enabled = 0;
		if(ch3.lengthEnabled && ch3.length && --ch3.length == 0)
			ch3.enabled = 0;
		if(ch4.lengthEnabled && ch4.length && --ch4.length == 0)
			ch4.enabled = 0;
	}

	//128 Hz: sweep (steps 2,6)
	if(seq_step == 2 || seq_step == 6){
		if(ch1.enabled && (ch1.sweepPeriod || ch1.sweepShift)){
			if(--ch1.sweepTimer == 0){
				ch1.sweepTimer = ch1.sweepPeriod ? ch1.sweepPeriod : 8;

				if(ch1.sweepPeriod && ch1.sweepShift){
					u16 N = ch1.sweep_shadowN;
					u16 d = (u16)(N >> ch1.sweepShift);
					u16 newN = ch1.sweepNeg ? (u16)(N - d) : (u16)(N + d);
					if(newN >= 2048){
						ch1.enabled = 0;
					}else{
						ch1.sweep_shadowN = newN;
						regs[0x13] = (u8)(newN & 0xFF);
						regs[0x14] = (u8)((regs[0x14] & ~7) | ((newN >> 8) & 7));
						ch1.phaseStep = calcStep_sq_fromN(newN);
						if(ch1.sweepShift){
							u16 d2 = (u16)(newN >> ch1.sweepShift);
							u16 t2 = ch1.sweepNeg ? (u16)(newN - d2) : (u16)(newN + d2);
							if(t2 >= 2048)
								ch1.enabled = 0;
						}
					}
				}
			}
		}
	}

	//64 Hz: envelopes (step 7)
	if(seq_step == 7){
		if(ch1.enabled && ch1.envPeriod){
			if(--ch1.envTimer == 0){
				ch1.envTimer = ch1.envPeriod;
				if(ch1.envAdd){
					if(ch1.vol < 15)
						++ch1.vol;
				}else{
					if(ch1.vol > 0)
						--ch1.vol;
				}
			}
		}
		if(ch2.enabled && ch2.envPeriod){
			if(--ch2.envTimer == 0){
				ch2.envTimer = ch2.envPeriod;
				if(ch2.envAdd){
					if(ch2.vol < 15)
						++ch2.vol;
				}else{
					if(ch2.vol > 0)
						--ch2.vol;
				}
			}
		}
		if(ch4.enabled && ch4.envPeriod){
			if(--ch4.envTimer == 0){
				ch4.envTimer = ch4.envPeriod;
				if(ch4.envAdd){
					if(ch4.vol < 15)
						++ch4.vol;
				}else{
					if(ch4.vol > 0)
						--ch4.vol;
				}
			}
		}
	}

	seq_step = (u8)((seq_step + 1) & 7);
}

static void stop_vgm(){
	applyRegister(0x26, 0x00);   //NR52 master off
	GB_PLAYING = 0;
	SilenceBuffer();
}

static void gb_reset_state(){
	memset(regs, 0, sizeof(regs));
	memset(&ch1, 0, sizeof(ch1));
	memset(&ch2, 0, sizeof(ch2));
	memset(&ch3, 0, sizeof(ch3));
	memset(&ch4, 0, sizeof(ch4));
	ch4.lfsr = 0x7FFF;

	nr50 = 0x77;
	nr51 = 0xFF;

	recalc_channel_weights();
	hpf_x1 = hpf_y1 = 0;
	seq_acc = 0;
	seq_step = 0;

	vgm_wait_44k = 0;
	vgm_samples_to_event = 0;
	vgmEnded = 0;
	applyRegister(0x26, 0x80);  //ensure APU is powered
}

static u8 start_vgm(u8 looping){
	stop_vgm();
	gb_reset_state();

	vgm_wait_44k = 0;
	vgm_samples_to_event = 0;
	vgmEnded = 0;

	if(vgm_size < 0x40)
		return 2;

	vgm_stream_open(VGM_BASE_ADDR, vgm_size, 0);

	//"Vgm "
	vgm_seek(0);
	if(vgm_getc()!='V' || vgm_getc()!='g' || vgm_getc()!='m' || vgm_getc()!=' ')
		return 3;

	//loop @ 0x1C rel to 0x1C
	vgm_seek(0x1C);
	u32 loopRel = vgm_get32le();
	vgmLoopOfs  = loopRel ? (0x1C + loopRel) : 0;

	//data @ 0x34 rel to 0x34, fallback 0x40
	vgm_seek(0x34);
	u32 dataRel = vgm_get32le();
	u32 dataPos = dataRel ? (0x34 + dataRel) : 0x40;
	if(dataPos >= vgm_size)
		return 4;

	vgm_seek(dataPos);

	GB_LOOPING = looping ? 1 : 0;
	GB_PLAYING = 1;

	//Pull through to first wait
	while(vgm_wait_44k == 0 && GB_PLAYING){
		vgm_feed_until_wait();
		if(vgmEnded){
			GB_PLAYING = 0;
			break;
		}
	}
	if(vgm_wait_44k == 0 && GB_PLAYING)
		vgm_wait_44k = 1;

	WaitVsync(1);
	return 0;
}

/*
static FRESULT load_vgm(u8 reload){
	(void)reload;
	//file name from slot 0 (GUI writes it there)
	u8 *as8 = (u8*)accum_span;
	SpiRamReadInto(0,0,as8,32);

	FRESULT fr = pf_open((const char*)as8);
	if(fr) return fr;

	while(rcv_spi() != 0xFF);
	SD_DESELECT();

	u32 addr  = VGM_BASE_ADDR;
	u8  bank  = (u8)(addr >> 16);
	u16 off16 = (u16)(addr & 0xFFFF);

	UINT br;
	u8   buf[512];
	vgm_size = 0;

	while(1){
		fr = pf_read(buf, sizeof(buf), &br);
		while(rcv_spi() != 0xFF);
		SD_DESELECT();
		if(fr) return fr;
		if(br == 0) break;  //EOF

		SpiRamSeqWriteStart(bank, off16);
		for(u16 i=0;i<br;i++){
			SpiRamSeqWriteU8(buf[i]);
			if(++off16 == 0) bank++;
		}
		SpiRamSeqWriteEnd();
		vgm_size += br;
	}
	return FR_OK;
}
*/

static FRESULT load_vgm(u8 reload){
	u8 *as8 = (u8 *)accum_span;
	if(!reload)
		ptime_min = ptime_sec = ptime_frame = 0;
	SetRenderingParameters(33, 10*8);
	cony = 1;
	DrawWindow(1, 0, 28,8,NULL,NULL,NULL);
	SpiRamReadInto(0,0,as8,32);//get file to open(GUI places the selection at 0)

	FRESULT fr = pf_open((const char *)as8);
	if(fr)
		return fr;

	u32 file_offset = strcmp_P((char *)as8, PSTR("/UZEGBP.UZE")) == 0 ? 61952UL : 0;
    if(fs.fsize <= file_offset || fs.fsize - file_offset > detected_ram - VGM_BASE_ADDR - 512UL)
        return FR_DISK_ERR;
    fr = pf_lseek(file_offset);
    if(fr) return fr;

	while(rcv_spi() != 0xFF);
	SD_DESELECT();

	u32 addr = VGM_BASE_ADDR;
	u8 bank = (u8)(addr >> 16);
	u16 off16 = (u16)(addr & 0xFFFF);

	UINT br;
	u8 buf[512];
	vgm_size = 0;

	while(1){
		fr = pf_read(buf, sizeof(buf), &br);
		while(rcv_spi() != 0xFF);
		SD_DESELECT();
		if(fr)
			return fr;
		if(br == 0)
			break;

		SpiRamSeqWriteStart(bank, off16);
		for(u16 i=0; i<br; i++){
			SpiRamSeqWriteU8(buf[i]);
			if(++off16 == 0){
				bank++;
			}
		}
		SpiRamSeqWriteEnd();
		vgm_size += br;
	}

	return FR_OK;
}


static inline void recalc_channel_weights(){
	//Each side gain = (level+1)/8 . We keep numerator 1..8 and fold both sides, then /16 at mix.
	u8 wR = (u8)((nr50     & 7) + 1);     //1..8
	u8 wL = (u8)((nr50>>4  & 7) + 1);     //1..8
	u8 er = (u8)( nr51     & 0x0F);       //right enables for ch1..4 (bits 0..3)
	u8 el = (u8)((nr51>>4) & 0x0F);       //left  enables for ch1..4 (bits 0..3)

	#define WFOR(ch) (u8)((((er>>(ch))&1 ? wR : 0) + ((el>>(ch))&1 ? wL : 0)))
	w_sq1 = WFOR(0);
	w_sq2 = WFOR(1);
	w_wv  = WFOR(2);
	w_ns  = WFOR(3);
	#undef WFOR
}


static inline s16 scale_by_w(s16 v, u8 w){
	//returns (v * w) >> 4 without multiply
	s16 acc = 0;
	if(w & 1)
		acc += v;
	if(w & 2)
		acc += (s16)(v<<1);
	if(w & 4)
		acc += (s16)(v<<2);
	if(w & 8)
		acc += (s16)(v<<3);
	return (s16)(acc >> 4);
}


static inline int8_t genSquare8(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;
	c->phaseAcc += c->phaseStep;
	u8 ph  = (u8)((c->phaseAcc >> 13) & 7);
	u8 bit = (u8)((c->duty_mask >> ph) & 1);
	return (int8_t)((int)bit * 2 * c->vol - 15); //-15..+15
}


static inline int8_t genWave8(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;

	c->phaseAcc += c->phaseStep;
	uint8_t idx = (uint8_t)((c->phaseAcc >> 11) & 0x1F);

	static const uint8_t kShift[4] = { 8, 0, 1, 2 };
	uint8_t sh = kShift[c->waveVolShift & 3];

	int v = ((int)c->waveRam[idx] << 1);   //0..30
	v >>= sh;
	return (int8_t)(v - 15);               //-15..+15
}


static inline int8_t genNoise8(GBChannel *c){
	if(CH_MUTED(c) || c->length == 0)
		return 0;
	if(--c->noiseTimer == 0){
		c->noiseTimer = c->noiseTimerPeriod;
		u16 val = c->lfsr;
		u16 shifted = (u16)(val >> 1);
		u16 xor_out = (u16)((val ^ shifted) & 1);
		u16 wide = (u16)(shifted | (xor_out << 14));
		if(c->short_mode)
			wide = (u16)((wide & ~(1u<<6)) | (xor_out << 6));
		c->lfsr = wide;
	}
	return (int8_t)(((c->lfsr & 1) ? (2 * c->vol) : 0) - 15);
}

//scale: (v * w) >> 4 using one 8×8 MUL -> 16-bit, then >>4
static inline int8_t scale8_w(int8_t v, uint8_t w){
	int16_t t = (int16_t)v * (int16_t)w;  //8×8->16
	return (int8_t)(t >> 4);
}


static inline void update_dmg(){
	PlayerInterface();

	if(!(play_state & PS_DRAWN)){
		ClearVram();
		DrawMap(5,0,buttons_map);
        PrintSongTitle(CONT_BAR_X/8, CONT_BAR_Y/8+2, SONG_TITLE_VISIBLE_CHARS);
		play_state |= PS_DRAWN;
    }else if(PlayerTitleAdvance(song_title_len, SONG_TITLE_VISIBLE_CHARS,
            &song_title_scroll, &song_title_hold, &song_title_tick)){
        PrintSongTitle(CONT_BAR_X/8, CONT_BAR_Y/8+2, SONG_TITLE_VISIBLE_CHARS);
    }

	//Pause or not playing? Silence next half then HUD
	if((play_state & PS_PAUSE) || !(play_state & PS_PLAYING)){
		SilenceBuffer();
		goto DRAW_TIMER;
	}

	SetRenderingParameters(33, 1);
	if(++ptime_frame >= 60u){
		ptime_frame = 0;
		if(++ptime_sec > 59u){
			ptime_sec = 0;
			if(++ptime_min > 99u)
				ptime_min = 99u;
		}
	}

	u16 base = (mix_bank ? 0u : 262u);

	if(!GB_PLAYING){
		for(u16 i=0; i<262u; i++)
			mix_buf[base + i] = 0x80u;
		return;
	}

	u16 remain = 262u;
	u8 *out = &mix_buf[base];

	while(remain){
		if(vgm_samples_to_event == 0u){
			uint32_t need44 = (uint32_t)remain * (uint32_t)ff_mul;
			need44 = (uint32_t)((((uint64_t)need44) * 44100u + (AUDIO_RATE_HZ-1)) / AUDIO_RATE_HZ);
			if(need44 < 1)
				need44 = 1;

			vgm_feed_until_wait(); // vgm_feed_until_wait_at_least(need44);
			vgm_samples_to_event = vgm_get_wait_as_audio_samples();
			if(vgm_samples_to_event == 0u){
				if(vgmEnded){
					while(remain--)
						*out++ = 0x80u;
					GB_PLAYING = 0;
					break;
				}
				vgm_samples_to_event = 1u;
			}
		}

		u16 chunk = (u16)((vgm_samples_to_event + ff_mul - 1u) / ff_mul);
		if(chunk > remain)
			chunk = remain;

		for(u16 i=0; i<chunk; i++){
			u16 inc = (u16)(ff_mul * 512u);
			seq_acc = (u16)(seq_acc + inc);
			while(seq_acc >= AUDIO_RATE_HZ){
				seq_acc = (u16)(seq_acc - AUDIO_RATE_HZ);
				gb_seq_tick();
			}

			int8_t s1 = genSquare8(&ch1);
			int8_t s2 = genSquare8(&ch2);
			int8_t sw = genWave8  (&ch3);
			int8_t sn = genNoise8 (&ch4);

			s16 m = 0;
			m += (s16)scale8_w(s1, w_sq1);
			m += (s16)scale8_w(s2, w_sq2);
			m += (s16)scale8_w(sw, w_wv );
			m += (s16)scale8_w(sn, w_ns);
			m >>= 1;

			s16 x  = m;
			s16 y  = (s16)(x - hpf_x1 + hpf_y1 - (hpf_y1 >> 8));
			hpf_x1 = x;
			hpf_y1 = y;
			*out++ = (u8)((u8)soft_clip_s8(y) + 128u);
		}

		u16 dec = (ff_mul == 2) ? (u16)(chunk << 1) : chunk;
		vgm_samples_to_event = (dec >= vgm_samples_to_event) ? 0u
		                          : (u16)(vgm_samples_to_event - dec);

		remain = (u16)(remain - chunk);
	}

DRAW_TIMER:
	UMPrint(PTIME_X,PTIME_Y,PSTR("  :  :  "));
	PrintByte(PTIME_X+8,PTIME_Y,(u8)(ptime_frame<<1),1);
	PrintByte(PTIME_X+5,PTIME_Y,ptime_sec,1);
	PrintByte(PTIME_X+2,PTIME_Y,ptime_min,0);
	UMPrintChar(PTIME_X+3,PTIME_Y,':');
	UMPrintChar(PTIME_X+6,PTIME_Y,':');

	SetRenderingParameters(33,24);
}


static void UMPrintChar(u8 x, u8 y, char c){
	if(c >= 'a')
		c -= 32;
	SetTile(x,y,(u8)(c-32));
}


static void UMPrint(u8 x, u8 y, const char *s){
	u8 soff = 0;
	for(;;){
		char c = pgm_read_byte(&s[soff++]);
		if(c == '\0')
			break;
		UMPrintChar(x++,y,c);
	}
}


static void UMPrintRam(u8 x, u8 y, char *s){
	u8 soff = 0;
	for(;;){
		char c = s[soff++];
		if(c == '\0')
			break;
		UMPrintChar(x++,y,c);
	}
}


static void DrawWindow(u8 x, u8 y, u8 w, u8 h, const char *title, const char *lb, const char *rb){
	SetTile(x+0,y+0,TILE_WIN_TLC);
	SetTile(x+w,y+0,TILE_WIN_TRC);
	SetTile(x+0,y+h,TILE_WIN_BLC);
	SetTile(x+w,y+h,TILE_WIN_BRC);

	for(u8 y2=y+1; y2<y+h; y2++){
		for(u8 x2=x+1; x2<(x+w); x2++)
			SetTile(x2, y2, 0);
	}
	for(u8 x2=x+1; x2<x+w; x2++){
		SetTile(x2,y,  TILE_WIN_TBAR);
		SetTile(x2,y+h,TILE_WIN_BBAR);
	}
	for(u8 y2=y+1; y2<y+h; y2++){
		SetTile(x,   y2,TILE_WIN_LBAR);
		SetTile(x+w, y2,TILE_WIN_RBAR);
	}
	if(title)
		UMPrint(x+1,y,  title);
	if(lb)
		UMPrint(x+1,y+h,lb);
	if(rb){
		u8 xo = x+w;
		for(u8 i=0;i<16;i++){
			if(pgm_read_byte(&rb[i])=='\0')
				break;
			xo--;
		}
		UMPrint(xo,y+h,rb);
	}
}


static u8 ButtonHit(u8 x, u8 y, u8 w, u8 h){
	if(sprites[0].x < (x<<3) || sprites[0].x > (x<<3)+(w<<3) ||
	   sprites[0].y < (y<<3) || sprites[0].y > (y<<3)+(h<<3))
		return 0;
	return 1;
}


static void LoadPreferences(){
	struct EepromBlockStruct ebs;
	ebs.id = UZENET_EEPROM_ID1; //reuse Uzenet color pref
	if(EepromReadBlock(ebs.id, &ebs) == 0){
		DDRC = ebs.data[29];
		masterVolume = 64;
	}else{
		DDRC = DEFAULT_COLOR_MASK;
		masterVolume = 64;
	}
}


static void SavePreferences(){
	struct EepromBlockStruct ebs;
	ebs.id = UZENET_EEPROM_ID1;

	if(EepromReadBlock(ebs.id, &ebs)){ //create if missing
		for(u8 i=0;i<30;i++)
			ebs.data[i] = 0;
		ebs.data[29] = DDRC;
		EepromWriteBlock(&ebs);
	}

	if(EepromReadBlock(ebs.id, &ebs) == 0){
		ebs.data[29] = DDRC;
		EepromWriteBlock(&ebs);
	}
}


static void SpiRamWriteStringEntryFlash(u32 pos, const char *s){
	vgm_disown_seq();
	SpiRamSeqWriteStart((u8)(pos>>16),(u16)(pos&0xFFFF));
	u8 i=0, c;
	for(; i<32; i++){
		c = pgm_read_byte(s++);
		SpiRamSeqWriteU8(c);
		if(!c)
			break;
	}
	while(++i < 32)
		SpiRamSeqWriteU8('\0');
	SpiRamSeqWriteEnd();
}


static void SpiRamWriteStringEntry(u32 pos, char prefix, char *s){
	vgm_disown_seq();
	SpiRamSeqWriteStart((u8)(pos>>16),(u16)(pos&0xFFFF));
	u8 i=0;
	if(prefix){
		SpiRamSeqWriteU8(prefix);
		i++;
	}
	for(; i<32; i++){
		u8 c = *s++;
		SpiRamSeqWriteU8(c);
		if(!c)
			break;
	}
	while(++i < 32)
		SpiRamSeqWriteU8('\0');
	SpiRamSeqWriteEnd();
}


static u16 SpiRamStringLen(u32 pos){
	vgm_disown_seq();
	SpiRamSeqReadStart((u8)(pos>>16),(u16)(pos&0xFFFF)); seeks_per_frame++;
	u16 len=0;
	while(SpiRamSeqReadU8()!=0 && len<4096)
		len++;
	SpiRamSeqReadEnd();
	return len;
}


static u8 SpiRamPrintString(u8 x, u8 y, u32 pos, u8 invert, u8 fill){
	vgm_disown_seq();
	SpiRamSeqReadStart((u8)(pos>>16),(u16)(pos&0xFFFF));  seeks_per_frame++;
	u8 ret=255;
	for(;;){
		char c = SpiRamSeqReadU8();
		if(ret==255)
			ret = (c=='/')?1:0;
		if(c=='\0'){
			while(fill){
				SetTile(x++,y,0);
				fill--;
			}
			break;
		}
		if(invert)
			c += 64;
		if(fill)
			fill--;
		UMPrintChar(x++,y,c);
	}
	SpiRamSeqReadEnd();
	return ret;
}


static void SpiRamCopyStringNoBuffer(u32 dst, u32 src, u8 max){
	while(max--){
		char c = SpiRamReadU8(0,(u16)(src&0xFFFF));
		SpiRamWriteU8((u8)(dst>>16),(u16)(dst&0xFFFF), c);
		if(!c)
			return;
		src++; dst++;
	}
	dst--;
	SpiRamWriteU8(0,(u16)(dst&0xFFFF), '\0');
}


static u8 IsRootDir(){
	u32 base = (u32)(detected_ram-512)+1; //assumes first char is '/'
	u8 c = SpiRamReadU8((u8)(base>>16),(u16)(base&0xFFFF));
	return (c==0)?1:0;
}


static void PreviousDir(){
	vgm_disown_seq();
	u32 base = (u32)(detected_ram-512);
	u16 slen = SpiRamStringLen(base);
	u32 last_slash = 0;
	SpiRamSeqReadStart((u8)(base>>16),(u16)(base&0xFFFF)); seeks_per_frame++;
	for(u16 i=0;i<slen-1;i++){
		if(SpiRamSeqReadU8()=='/')
			last_slash = i;
	}
	SpiRamSeqReadEnd();
	if(last_slash == 0)
		last_slash = 1;
	base += (u32)last_slash;
	SpiRamWriteU8((u8)(base>>16),(u16)(base&0xFFFF),0);
}


static void NextDir(char *s){
	u32 base = (u32)(detected_ram-512);
	if(s==NULL){
		SpiRamWriteStringEntryFlash(base, PSTR("/"));
		return;
	}
	base += (u32)SpiRamStringLen(base);
	u8 isroot = IsRootDir();
	SpiRamSeqWriteStart((u8)(base>>16),(u16)(base&0xFFFF));
	if(!isroot)
		SpiRamSeqWriteU8('/');
	while(1){
		u8 c = *s++;
		if(c==0)
			break;
		SpiRamSeqWriteU8(c);
	}
	SpiRamSeqWriteEnd();
}


static u8 LoadDirData(u8 entry){
	total_files = 0;
	u8 *as8 = (u8 *)accum_span;

	SpiRamReadInto(0,0,as8,64);//save last loaded song, if any
	u32 base = (u32)(detected_ram-64);
	SpiRamWriteFrom((u8)(base>>16),(u16)(base&0xFFFF),as8,64);

	base = (u32)(entry*32UL);
	SpiRamReadInto((u8)(base>>16),(u16)(base&0xFFFF),as8,32);//load selected filename from GUI
	base = (u32)(detected_ram-512);
	SpiRamReadInto((u8)(base>>16),(u16)(base&0xFFFF),as8,256);//load current directory
	FRESULT res;
	FILINFO fno;
	DIR dir;
	res = pf_opendir(&dir, (const char *)as8);
	if(res == FR_OK){
		while(1){
			res = pf_readdir(&dir, &fno);
			if(res != FR_OK || fno.fname[0] == 0)
				break;

			if((fno.fattrib & AM_DIR)){
				SpiRamWriteStringEntry((u32)(total_files*32), '/', fno.fname);
				total_files++;
			}else{
				u8 valid = 0;
				for(u8 i=0; i<13-3; i++){
					if(fno.fname[i+0] == 0)
						break;
					if((fno.fname[i+0] == '.') && (fno.fname[i+1] == 'V') && (fno.fname[i+2] == 'G') && ((fno.fname[i+3] == 'M') || (fno.fname[i+3] == 'Z'))){
						valid = 1;
						break;
					}
				}
				if(valid){
					SpiRamWriteStringEntry((u32)(total_files*32), 0, fno.fname);
					total_files++;
				}
			}
		}
		dirty_sectors = 1+((total_files*64)/512);
		return 0;
	}
	dirty_sectors = 1+((total_files*64)/512);
	return res;
}


static void InputDeviceHandler(){ //requires kernel to NOT read controllers during VSYNC
	u8 i;
	joypad1_status_lo = joypad2_status_lo = joypad1_status_hi = joypad2_status_hi = 0;

	JOYPAD_OUT_PORT |= _BV(JOYPAD_LATCH_PIN);
	for(i=0;i<8+1;i++)
		Wait200ns();
	JOYPAD_OUT_PORT &= ~(_BV(JOYPAD_LATCH_PIN));

	for(i=0;i<16;i++){
		joypad1_status_lo >>= 1;
		joypad2_status_lo >>= 1;
		JOYPAD_OUT_PORT &= ~(_BV(JOYPAD_CLOCK_PIN));
		if((JOYPAD_IN_PORT&(1<<JOYPAD_DATA1_PIN))==0)
			joypad1_status_lo |= (1<<15);
		if((JOYPAD_IN_PORT&(1<<JOYPAD_DATA2_PIN))==0)
			joypad2_status_lo |= (1<<15);
		JOYPAD_OUT_PORT |= _BV(JOYPAD_CLOCK_PIN);
		for(u8 j=0;j<33+1;j++)
			Wait200ns();
	}

	if(joypad1_status_lo==(BTN_START+BTN_SELECT+BTN_Y+BTN_B) ||
	   joypad2_status_lo==(BTN_START+BTN_SELECT+BTN_Y+BTN_B))
		SoftReset();

	for(i=0;i<8+1;i++)
		Wait200ns();

	for(i=0;i<16;i++){
		joypad1_status_hi <<= 1;
		joypad2_status_hi <<= 1;
		JOYPAD_OUT_PORT &= ~(_BV(JOYPAD_CLOCK_PIN));
		if((JOYPAD_IN_PORT&(1<<JOYPAD_DATA1_PIN))==0)
			joypad1_status_hi |= 1;
		if((JOYPAD_IN_PORT&(1<<JOYPAD_DATA2_PIN))==0)
			joypad2_status_hi |= 1;
		JOYPAD_OUT_PORT |= _BV(JOYPAD_CLOCK_PIN);
		for(u8 j=0;j<33+1;j++)
			Wait200ns();
	}
}

static void UpdateCursor(u8 ylimit){
	InputDeviceHandler();
	oldpad = pad;
	pad = ReadJoypad(0);

	u8 speed = (pad & BTN_SR) ? 1 : 2;

	if(pad & BTN_LEFT){
		if(sprites[0].x < speed)
			sprites[0].x = 0;
		else
			sprites[0].x -= speed;
	}else if(pad & BTN_RIGHT){
		if(sprites[0].x+speed > (SCREEN_TILES_H*TILE_WIDTH)-9)
			sprites[0].x = (SCREEN_TILES_H*TILE_WIDTH)-9;
		else
			sprites[0].x += speed;
	}

	if(pad & BTN_UP){
		if(sprites[0].y < speed)
			sprites[0].y = 0;
		else
			sprites[0].y -= speed;
	}else if(pad & BTN_DOWN){
		if(sprites[0].y+8+speed > ylimit+3)
			sprites[0].y = ylimit-8+3;
		else
			sprites[0].y += speed;
	}

	for(u8 i=0;i<2;i++){
		u16 p = ReadJoypad(i);
		if(!(p & MOUSE_SIGNATURE))
			continue;

		u8 xsign, ysign;
		u16 deltax, deltay;
		if(i==0){
			deltax = (joypad1_status_hi & 0b0000000001111111);
			deltay = (joypad1_status_hi & 0b0111111100000000)>>8;
			xsign  = (joypad1_status_hi & 0b1000000000000000)?1:0;
			ysign  = (joypad1_status_hi & 0b0000000010000000)?1:0;
		}else{
			deltax = (joypad2_status_hi & 0b0000000001111111);
			deltay = (joypad2_status_hi & 0b0111111100000000)>>8;
			xsign  = (joypad2_status_hi & 0b1000000000000000)?1:0;
			ysign  = (joypad2_status_hi & 0b0000000010000000)?1:0;
		}

		if(xsign){
			deltax = (u16)(-deltax);
			deltax = (u16)(deltax + sprites[0].x);
			sprites[0].x = (u8)((deltax < 0)?0:deltax);
		}else{
			deltax = (u16)(deltax + sprites[0].x);
			sprites[0].x = (u8)((deltax > (SCREEN_TILES_H*TILE_WIDTH)-8)?(SCREEN_TILES_H*TILE_WIDTH)-8:deltax);
		}

		if(ysign){
			deltay = (u16)(-deltay);
			deltay = (u16)(deltay + sprites[0].y);
			sprites[0].y = (u8)((deltay < 0)?0:deltay);
		}else{
			deltay = (u16)(deltay + sprites[0].y);
			sprites[0].y = (u8)((deltay > ylimit-4)?(ylimit-4):deltay);
		}
	}
}


static void PlayerInterface(){
	UpdateCursor(24);

	u8 btn, newclick = 0;
	if(sprites[0].y >= (CONT_BAR_Y+CONT_BTN_H) || sprites[0].x < CONT_BAR_X || sprites[0].x >= CONT_BAR_X+CONT_BAR_W)
		btn = 255;
	else
		btn = (u8)((sprites[0].x-CONT_BAR_X)/CONT_BTN_W);

	static u8 lastbtn = 255;
	if((pad & (BTN_Y|BTN_MOUSE_LEFT)) && !(oldpad & (BTN_Y|BTN_MOUSE_LEFT))){
		lastbtn = btn;
		newclick = 1;
	}

	if(lastbtn != 255){
		u8 moff = (u8)(2+(lastbtn*2));
		u8 xoff = (u8)((CONT_BAR_X/8)+(lastbtn*(CONT_BTN_W/8)));
		if(pad & BTN_Y){
			SetTile(xoff+0,(CONT_BAR_Y/8)+0,pgm_read_byte(&pressed_map[moff++]));
			SetTile(xoff+1,(CONT_BAR_Y/8)+0,pgm_read_byte(&pressed_map[moff]));
			moff += (CONT_BAR_W/TILE_WIDTH)-1;
			SetTile(xoff+0,(CONT_BAR_Y/8)+1,pgm_read_byte(&pressed_map[moff++]));
			SetTile(xoff+1,(CONT_BAR_Y/8)+1,pgm_read_byte(&pressed_map[moff]));
		}else{
			SetTile(xoff+0,(CONT_BAR_Y/8)+0,pgm_read_byte(&buttons_map[moff++]));
			SetTile(xoff+1,(CONT_BAR_Y/8)+0,pgm_read_byte(&buttons_map[moff]));
			moff += (CONT_BAR_W/TILE_WIDTH)-1;
			SetTile(xoff+0,(CONT_BAR_Y/8)+1,pgm_read_byte(&buttons_map[moff++]));
			SetTile(xoff+1,(CONT_BAR_Y/8)+1,pgm_read_byte(&buttons_map[moff]));
			lastbtn = 255;
		}
	}

	ff_mul = 1;

	if(newclick){
		if(play_state & PS_LOADED){
			if(btn == 2){
				if(play_state & PS_PAUSE)
					play_state ^= PS_PAUSE;
				else
					play_state = PS_LOADED|PS_PAUSE;
			}else if(btn == 3){
				play_state = PS_LOADED|PS_DRAWN|PS_PLAYING;
			}else if(btn == 4){
				play_state = PS_LOADED|PS_DRAWN|PS_PLAYING;
			}
		}
		if(btn == 6){
			WaitVsync(1);
			FileSelectWindow();
			pad = oldpad = 0b0000111111111111;
			WaitVsync(1);
			play_state &= ~PS_DRAWN;
		}else if(btn == 8){
			if(masterVolume)
				masterVolume--;
		}else if(btn == 9){
			masterVolume++;
			if(masterVolume > 64)
				masterVolume = 64;
		}else if(btn == 10){
			DDRC = DDRC-1;
			u8 bad=1;
			while(bad){
				bad=0;
				for(u8 i=0;i<sizeof(bad_masks);i++){
					if(DDRC == pgm_read_byte(&bad_masks[i])){
						bad=1; DDRC=DDRC-1; break;
					}
				}
			}
		}else if(btn == 11){
			DDRC = DDRC+1;
			u8 bad=1;
			while(bad){
				bad=0;
				for(u8 i=0;i<sizeof(bad_masks);i++){
					if(DDRC == pgm_read_byte(&bad_masks[i])){
						bad=1; DDRC=DDRC+1; break;
					}
				}
			}
		}else if(btn == 12){
			SavePreferences();
		}
	}
	if(lastbtn != 255){
		if(lastbtn == 4)
			ff_mul = 2; //fast-forward while holding
	}
}


static void UpdateCurrentTitleFromLoadedVGM(void){
    char *title = (char *)(void *)accum_span;
    u32 base = detected_ram - 128UL;
    vgm_disown_seq();
    if(!VgmGd3ReadField(TitleReadByte, VGM_BASE_ADDR, vgm_size,
                       VGM_GD3_TRACK_EN, title, PLAYER_TITLE_BYTES)){
        SpiRamReadInto(0, 0, (u8 *)title, 32);
        title[31] = 0;
    }
    song_title_len = (u8)strlen(title);
    SpiRamWriteFrom((u8)(base >> 16), (u16)base,
                    (u8 *)title, (u16)song_title_len + 1U);
    song_title_scroll = song_title_tick = 0;
    song_title_hold = PLAYER_TITLE_HOLD;
}

static void PrintSongTitle(u8 x, u8 y, u8 len){
    u32 base = detected_ram - 128UL;
    vgm_disown_seq();
    for(u8 i = 0; i < len; i++){
        u8 index = PlayerTitleIndex(song_title_len, song_title_scroll, i, len);
        if(index == PLAYER_TITLE_BLANK) SetTile(x + i, y, 0);
        else UMPrintChar(x + i, y, (char)TitleReadByte(base + index));
    }
}


static void FileSelectWindow(){
	SilenceBuffer();
	ClearVram();
	SetRenderingParameters(33, SCREEN_TILES_V*TILE_HEIGHT);

	u8 layer = 1;
	u8 loaded_dir = 0;
	u8 notroot = 0;
	u16 foff = 0;
	u8 lastclick = 255;
	u8 last_line = 255;
	while(1){
		WaitVsync(1);
		UpdateCursor(SCREEN_TILES_V*TILE_HEIGHT);
#if PLAYER_NETWORK
        if((pad & BTN_SR) && !(oldpad & BTN_SR)){
            PlayerBrowseNetwork();
            goto FILE_SELECT_END;
        }
#endif
		u8 line = sprites[0].y/8;
		u8 click = 0;
		if(lastclick < 20)
			lastclick++;
		if(pad & (BTN_Y|BTN_SL|BTN_SR|BTN_MOUSE_LEFT) && !(oldpad & (BTN_Y|BTN_SL|BTN_SR|BTN_MOUSE_LEFT)))
			click = 1;

		if(layer == 0){
			DrawWindow(8,2,14,5,PSTR("Open File"),PSTR("Cancel"),NULL);
			UMPrint(10,4,PSTR("SD Card(L)"));
			UMPrint(10,5,PSTR("Network(R)"));
			if(line == 4 || line == 5){
				for(u8 i=9; i<8+14; i++)
					vram[(line*VRAM_TILES_H)+i] += 64;
			}

			if(click){
				if(pad & (BTN_SL|BTN_SR)){
					layer = (pad&BTN_SL)?1:2;
				}else if(line == 7 && sprites[0].x > 9*8 && sprites[0].x < 15*8){
					goto FILE_SELECT_END;
				}else if(line == 4){
					layer = 1;
				}else if(line == 5){
					layer = 2;
				}
			}
		}else if(layer == 1){
			u8 *as8 = (u8 *)accum_span;
			DrawWindow(4,2,22,SCREEN_TILES_V-3,PSTR("Select File"),PSTR("Cancel"),NULL);
#if PLAYER_NETWORK
            PlayerTextFlash(19,2,PSTR("R:NET"));
#endif
			u8 fline = 0;
			if(line < 4)
				fline = (foff)?foff+1:0;
			else if(line > 3 && line < 4+10 && (foff+(line-4)) < total_files)
				fline = (foff+(line-3));
			else
				fline = ((foff+10)>total_files)?total_files:foff+10;
			PrintInt(16,SCREEN_TILES_V-1,fline,1);
			PrintInt(25,SCREEN_TILES_V-1,total_files,1);
			UMPrint(18,SCREEN_TILES_V-1,PSTR("of"));
			SetTile(26,2,TILE_WIN_SCRU);
			SetTile(26,SCREEN_TILES_V-1,TILE_WIN_SCRD);
			if(!loaded_dir){
				LoadDirData(0);
				loaded_dir = 1;
				notroot = !IsRootDir();
				UMPrint(0,0,PSTR("Dir: "));
				SpiRamPrintString(5,0,(u32)(detected_ram-512),0,SCREEN_TILES_H-6);
			}
			UMPrint(5,3,notroot?PSTR(".."):PSTR("."));

			for(u16 i=0; i<10; i++){
				if(foff+i >= total_files)
					break;
				SpiRamPrintString(5,4+i,((foff+i)*32),0,0);
				if(line == i+4){
					for(u8 k=5; k<26; k++)
						vram[(line*VRAM_TILES_H)+k] += 64;
				}
			}
			if(last_line != line){
				last_line = line;
				if(line > 3 && line < 4+10 && (foff+(line-4)) < total_files){
					u32 fbase = (u32)((foff+(line-4))*32);
					SpiRamReadInto((u8)(fbase>>16), (u16)(fbase&0xFFFF), as8, 32);
					if(as8[0] != '/'){
						FRESULT res;
						for(u8 i=0; i<3; i++){
							res = pf_open((const char *)as8);
							if(!res){
								pf_lseek(0);
								break;
							}
							WaitVsync(30);
						}
						if(!res){
							WORD br;
							pf_read(as8,0x80,&br);
							while(rcv_spi() != 0xFF);
							UMPrint(0,1,PSTR("Title:"));
							UMPrintRam(7,1,(char *)as8);
							u8 slen = 0;
							for(u8 i=0; i<20; i++){
								if(as8[i] == 0)
									break;
								slen++;
							}
							for(u8 i=slen+7; i<20+7; i++)
								SetTile(i, 1, 0);
						}
					}else{
						UMPrint(0,1,PSTR("(Directory)"));
						for(u8 i=11; i<7+20; i++)
							SetTile(i,1,0);
					}
				}else{
					for(u8 i=0; i<7+20; i++)
						SetTile(i,1,0);
				}
			}
			if(click){
				if(ButtonHit(4, SCREEN_TILES_V-1, 6, 1)){
					goto FILE_SELECT_END;
				}else if(ButtonHit(26,2,1,1)){
					if(foff < 10)
						foff = 0;
					else
						foff -= 10;
				}else if(ButtonHit(26,SCREEN_TILES_V-1,1,1)){
					if(foff+10 <= total_files)
						foff += 10;
				}else if(ButtonHit(5,4,20,10)){
					if(foff+(line-4) < total_files){
						SpiRamCopyStringNoBuffer(0, (u32)((foff+(line-4))*32), 32);
						char c = SpiRamReadU8(0, 0);
						if(c == '/'){
							loaded_dir = 0;
							SpiRamReadInto(0,1,as8,64);
							NextDir((char *)as8);
						}else{
							FRESULT fr = load_vgm(0);
							if(fr == FR_OK && start_vgm(1) == 0){
                                UpdateCurrentTitleFromLoadedVGM();
								ff_mul = 1;
								play_state = PS_LOADED | PS_PLAYING;
							}else{
								GB_PLAYING = 0;
								SpiRamWriteU8(0,0,0);
								ClearVram();
								loaded_dir = 0;
							}
							goto FILE_SELECT_END;
						}
						goto FILE_SELECT_END;
					}
				}else if(ButtonHit(5,3,20,1)){
					if(notroot){
						PreviousDir();
						loaded_dir = 0;
					}
				}
			}
		}else{
			break;
		}
	}
FILE_SELECT_END:
	/* Cancelling the browser preserves the current title. */
	play_state &= ~PS_DRAWN;
	PrintSongTitle((CONT_BAR_X/8),(CONT_BAR_Y/8)+2,SONG_TITLE_VISIBLE_CHARS);
	if(sprites[0].y > 20)
		sprites[0].y = 18;
	WaitVsync(1);
}


void Intro(){
	return;
	UMPrint(2,8,PSTR("UzeDMG - GameBoy Audio"));
	FadeIn(4,1);
	WaitVsync(120);
	FadeOut(3,1);
	FadeIn(1,0);
}


int main(){
	SetFontTilesIndex(0);
	SetTileTable(tile_data);
	SetSpritesTileTable(tile_data);
	ClearVram();
	Intro();
	DrawWindow(1, 1, 28,10,NULL,NULL,NULL);
	do{
		WaitVsync(1);
	}while(DDRC != 255);
	LoadPreferences();

	//Mount SD
	FRESULT res;
	u8 i;
	for(i=0; i<10 ; i++){
		res = pf_mount(&fs);
		if(!res){
			UMPrint(3,cony++,PSTR("Mounted SD Card"));
			i = 0;
			break;
		}
	}
	if(i){
		PrintByte(20,cony,res,0);
		UMPrint(3,cony++,PSTR("ERROR: SD Mount:"));
		goto MAIN_FAIL;
	}

	u8 bank_count = SpiRamInitGetSize();
	if(!bank_count){
		UMPrint(3,cony++,PSTR("ERROR: No SPI RAM detected"));
		goto MAIN_FAIL;
	}else{
		detected_ram = (u32)(bank_count*(64UL*1024UL));
		u8 moff = 21; //>=65536
		if(bank_count > 1)
			moff++;
		if(bank_count > 15)
			moff++;

		PrintLong(moff,cony,(u32)detected_ram/1024UL);
		UMPrintChar(moff+1,cony,'K');
		UMPrint(3,cony++,PSTR("SPI RAM Detected:"));
		WaitVsync(60);
	}

	GB_PLAYING = 0;
	play_state = 0;
	ff_mul = 1;

	vgmEnded = 0;
	vgm_wait_44k = 0;
	vgm_samples_to_event = 0;

	vgmC.base = VGM_BASE_ADDR;
	vgmC.size = 0;
	vgmC.pos  = 0;
	vgmC.buf_start = 0;
	vgmC.buf_len   = 0;

	seq_acc = 0;
	seq_step = 0;
	memset(regs, 0, sizeof(regs));
	memset(&ch1, 0, sizeof(ch1));
	memset(&ch2, 0, sizeof(ch2));
	memset(&ch3, 0, sizeof(ch3));
	memset(&ch4, 0, sizeof(ch4));
	ch4.lfsr = 0x7FFF;

	NextDir(NULL);
    SpiRamWriteStringEntryFlash(0, PSTR("/UZEGBP.UZE"));
    if(load_vgm(0) == FR_OK && start_vgm(1) == 0){
        UpdateCurrentTitleFromLoadedVGM();
        play_state = PS_LOADED | PS_PLAYING;
    }
	SpiRamPrintString(4,0,(u32)(detected_ram-512),0,4);
	SetRenderingParameters(33,16);

	sprites[0].tileIndex = TILE_CURSOR;
	sprites[0].flags = sprites[0].x = sprites[0].y = 0;

	while(1){
		WaitVsync(1);
		seeks_per_frame = 0;
		update_dmg();
		//PrintLong(8,0,seeks_per_frame);
	}
MAIN_FAIL:
	WaitVsync(240);
	SoftReset();
	return 0;
}

#if PLAYER_NETWORK
static void PlayerPrepareNetwork(void){vgm_disown_seq();}
static u8 PlayerStartNetworkFile(u32 size){vgm_size=size; if(start_vgm(1)) return 0; UpdateCurrentTitleFromLoadedVGM(); play_state=PS_LOADED|PS_PLAYING; return 1;}
static void PlayerRestoreBundledFile(void){SpiRamWriteStringEntryFlash(0,PSTR(PLAYER_ROM_PATH)); if(load_vgm(0)==FR_OK) PlayerStartNetworkFile(vgm_size);}
#endif
