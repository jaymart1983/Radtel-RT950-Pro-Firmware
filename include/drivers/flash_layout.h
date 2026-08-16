/*
 * flash_layout.h - SPI flash memory map for RT-950 Pro
 *
 * External NOR flash: NOT a Winbond W25Q16, despite what this file used to say.
 *
 * Measured JEDEC ID on a physical radio: 5E 40 16.
 *   0x5E  manufacturer -- NOT Winbond (0xEF)
 *   0x16  capacity     -- JEDEC encodes this as a power of two, so 2^22 = 4 MB.
 *                         A W25Q16 would report 0x15 (2 MB).
 *
 * Confirmed non-destructively rather than trusting the ID: a 2 MB part ignores
 * the top address bit, so 0x200000 would alias back to 0x000000. It does not --
 * 0x000000 holds the channel table ("GMRS 1") while 0x200000 holds entirely
 * different, non-erased data. The part is at least 4 MB.
 *
 * The space above the region this header describes has since been mapped by
 * walking all 1024 sectors and classifying each. See the OCCUPANCY MAP block
 * below: the upper half of the device is a GB2312 font and a resource
 * archive, both of which the OEM relies on. Nothing in this firmware writes
 * there, and nothing should without moving them first.
 * Interface: SPI2 (PB12=CS, PB13=SCK, PB14=MISO, PB15=MOSI)
 *
 * Layout verified against V0.27 firmware + KDH server config JSON.
 * CPS/BLE-accessible regions: 0x000000-0x00D300 + 0x00FFFF-0x01007F
 * Firmware-internal regions: 0x00E000, 0x00F000, 0x010000+
 *
 * Channel memory: 990 channels x 32 bytes at 0x000000 (ends 0x007BC0)
 * Calibration: fixed at 0x00F000 (not wear-leveled, not CPS-accessible)
 * Settings: multiple sectors (0x008000-0x010FFF)
 */

#ifndef DRIVERS_FLASH_LAYOUT_H
#define DRIVERS_FLASH_LAYOUT_H

#include <stdint.h>

/* Flash geometry ---------------------------------------------------- */
#define FLASH_TOTAL_SIZE        0x400000    /* 4 MB -- see the header note.
                                             * Was 0x200000, based on a
                                             * W25Q16 that is not the fitted
                                             * part. */
#define FLASH_PAGE_SIZE         256         /* Bytes per write page */
#define FLASH_SECTOR_SIZE       4096        /* 4 KB erase sector */
#define FLASH_BLOCK_SIZE_32K    (32 * 1024)
#define FLASH_BLOCK_SIZE_64K    (64 * 1024)

/* ====================================================================
 *  OCCUPANCY MAP -- measured, not inferred
 *
 *  Every 4 KB sector of the 4 MB device was read and classified. Populated
 *  regions:
 *
 *    0x000000-0x013FFF   config: channels, VFO, settings, cal, APRS
 *    0x080000-0x080FFF   4 KB, single sector, contents not identified
 *    0x090000-0x0B5FFF   boot splash, 240x320 RGB565 (0x25800 used)
 *    0x0E0000-0x1D4FFF   fonts -- CJK, three ASCII sets, and an
 *                        unidentified 420 KB span (see below)
 *    0x200000-0x2CAFFF   resource archive (see below)
 *    0x2CB000-0x3FFFFF   erased -- 1236 KB free, the only large free span
 *
 *  Everything else is erased.
 * ==================================================================== */

/* Font region: 0x0E0000 - 0x1D4FFF ---------------------------------
 *
 * Not one font but several, laid out back to back:
 *
 *   0x0E0000-0x15BED0   GB2312 24x24 CJK, 6768 glyphs, 75 B each
 *   0x15C000            ASCII large,   13x24,  39 B/glyph
 *   0x15CF00            GB2312 16x16,  32 B/glyph  <- full GB2312, symbols too
 *   0x19C1C0            GB2312 12x16,  24 B/glyph
 *   0x1C3C40            ASCII medium,  8x12,   12 B/glyph
 *   0x1D35C8            display font,  192 B/glyph = 32x48 exactly; only
 *                       ~6.7 KB remains before the erased zone at 0x1D5000,
 *                       so roughly 34 glyphs -- digits and symbols for the
 *                       big frequency readout, not a full ASCII set.
 *
 * All three CJK faces are column-major, LSB = topmost pixel of a page, and all
 * were confirmed the same way: predict a character's address from its GB2312
 * code, fetch those bytes, render them, and check the glyph is the one asked
 * for. 0xD6D0, 0xB9FA, 0xB5E7 and 0xCCA8 came back as the right characters
 * from every face.
 *
 * The two 0xB0A1-based faces index hanzi directly:
 *
 *     addr = base + ((hi - 0xB0) * 94 + (lo - 0xA1)) * stride
 *
 * The 16x16 face is different: it starts at 0xA1A1 and so includes the symbol
 * rows (its glyph 0 is the ideographic space, which is why the table opens
 * with blank bytes). GB2312 has no rows 0xAA-0xAF and the table reserves no
 * space for them, so hanzi begin 9 rows in, not (hi - 0xA1) rows in:
 *
 *     idx  = (hi >= 0xB0) ? 9*94 + (hi - 0xB0)*94 + (lo - 0xA1)
 *                         :        (hi - 0xA1)*94 + (lo - 0xA1)
 *     addr = 0x15CF00 + idx * 32
 *
 * Getting that wrong is not obvious from a dump: indexing as if 0xAA-0xAF
 * existed still lands on real, well-formed hanzi -- just the wrong ones.
 *
 * The CJK table's extent is a useful independent check on its geometry:
 * GB2312 0xB0A1..0xF7FE is 72 rows of 94 = 6768 code points, and
 * 6768 * 75 = 0x7BE50, which ends at 0x15BE50 -- immediately below the large
 * ASCII font that the V0.27 disassembly independently places at 0x15C000.
 * Measured end of non-erased data is 0x15BED0.
 *
 * CJK glyphs are 24x24, stored as 25 columns x 3 pages of 8 rows = 75 bytes per
 * glyph, column-major, LSB = topmost pixel of the page. The 25th column is
 * inter-character spacing.
 *
 * Glyph 0 is the first GB2312 level-1 hanzi (0xB0A1), and characters follow
 * in code order, 94 per row:
 *
 *     addr = FLASH_ADDR_FONT_CJK + ((hi - 0xB0) * 94 + (lo - 0xA1)) * 75
 *
 * Verified by fetching five characters by computed address and rendering
 * them: 0xB0A1, 0xB5E7, 0xB9FA, 0xCCA8, 0xD6D0 came back as the expected
 * glyphs. */
#define FLASH_ADDR_FONT_CJK     0x0E0000
#define FLASH_FONT_CJK_END      0x15BED0    /* 6768 glyphs; ASCII large follows */
#define FLASH_FONT_CJK_COUNT    6768        /* GB2312 0xB0A1..0xF7FE */
#define FLASH_FONT_CJK_STRIDE   75          /* bytes per glyph */
#define FLASH_FONT_CJK_COLS     25          /* 24 drawn + 1 spacing */
#define FLASH_FONT_CJK_ROWS     24
#define FLASH_FONT_CJK_PAGES    3           /* 8 rows each */
#define FLASH_FONT_CJK_BASE_HI  0xB0        /* GB2312 code of glyph 0 */
#define FLASH_FONT_CJK_BASE_LO  0xA1
#define FLASH_FONT_CJK_ROW_LEN  94          /* code points per GB2312 row */

/* 16x16 GB2312 face -- full charset, indexed from 0xA1A1 (see note above) */
#define FLASH_ADDR_FONT_CJK16   0x15CF00
#define FLASH_FONT_CJK16_STRIDE 32
#define FLASH_FONT_CJK16_COLS   16
#define FLASH_FONT_CJK16_ROWS   16
#define FLASH_FONT_CJK16_SYMROWS 9          /* rows 0xA1-0xA9 precede the hanzi */

/* 12x16 GB2312 face -- hanzi only, indexed from 0xB0A1 */
#define FLASH_ADDR_FONT_CJK12   0x19C1C0
#define FLASH_FONT_CJK12_STRIDE 24
#define FLASH_FONT_CJK12_COLS   12
#define FLASH_FONT_CJK12_ROWS   16

/* Resource archive: 0x200000 - 0x2CAFFF ----------------------------
 *
 * Opens with an index of 8-byte records, little-endian:
 *
 *     struct { uint32_t size; uint32_t offset; }
 *
 * terminated by an all-0xFF record. 141 entries on this radio, sizes from
 * 278 bytes to 164,326.
 *
 * The offset field is biased: the stored value is 0x180000 below the real
 * flash address. The first entry reads 0x080800 and the payload actually
 * begins at 0x200800; the last entry ends at a stored 0x14AF82, i.e. a real
 * 0x2CAF82 -- which is the final byte of the populated region, so the bias is
 * confirmed at both ends.
 *
 *     real_addr = FLASH_ADDR_RESOURCES + (index_offset - 0x080800) + 0x800
 *               = index_offset + FLASH_RESOURCE_OFFSET_BIAS
 *
 * Contents are not yet identified per entry. The size distribution (many
 * 1-2 KB records plus a few very large ones) is consistent with voice
 * prompts alongside a handful of bitmaps. */
#define FLASH_ADDR_RESOURCES        0x200000
#define FLASH_RESOURCES_END         0x2CB000
#define FLASH_RESOURCE_OFFSET_BIAS  0x180000
#define FLASH_RESOURCE_INDEX_ENTRY  8       /* bytes: size + offset */

/* Free space: 0x2CB000 - 0x3FFFFF (1236 KB), erased and unused ----- */
#define FLASH_ADDR_FREE             0x2CB000

/* Channel memory: 0x000000 - 0x007BBF (31,680 bytes) --------------- */
#define FLASH_ADDR_CHANNELS     0x000000
#define CHANNEL_RECORD_SIZE     0x20        /* 32 bytes per channel (BCD) */
#define CHANNEL_COUNT_MAX       990         /* 990 channels (verified via server) */
#define CHANNELS_PER_SECTOR     128         /* 128 x 32 = 4096 */
#define CHANNEL_SECTORS         8

/*
 * Channel record (32 bytes) - verified from KDH server configJSON:
 *
 *   Byte   Field                Encoding
 *   -----  -------------------  --------------------------------------
 *   0-3    RX frequency         Packed BCD, LE digit order (Hz/10)
 *   4-7    TX frequency         Packed BCD, LE digit order (Hz/10)
 *   8      RX CTCSS/DCS hi      Index high byte into 261-entry table
 *   9      RX CTCSS/DCS lo      Index low byte
 *   10     TX CTCSS/DCS hi      Index high byte
 *   11     TX CTCSS/DCS lo      Index low byte
 *   12     Signal Code          0-14 (DTMF group index)
 *   13     PTT-ID               0=OFF, 1=BOT, 2=EOT, 3=BOTH
 *   14     Power[3:0]           0=High, 1=Mid, 2=Low
 *          Scramble[7:4]        0=OFF, 1=ON
 *   15     RxModMode[0]         0=FM, 1=AM
 *          TxEnable[1]          0=OFF, 1=ON
 *          ScanAdd[2]           0=OFF, 1=ON
 *          BusyLock[3]          0=OFF, 1=ON
 *          Encryption[5:4]      0=OFF, 1=DCP1, 2=DCP2, 3=DCP3
 *          NarrowWide[6]        0=Wide(25k), 1=Narrow(12.5k)
 *   16-19  Reserved
 *   20-31  Channel Name         12 bytes ASCII, space-padded
 *
 *   V0.27 verification: name write @ 0x0800EFEA stores 12 bytes
 *   at record offset 0x14 (20) via three str instructions.
 */
typedef struct __attribute__((packed)) {
    uint8_t  rx_freq_bcd[4];    /* RX freq BCD */
    uint8_t  tx_freq_bcd[4];    /* TX freq BCD */
    uint8_t  rx_ctcss_hi;       /* RX CTCSS/DCS index high byte */
    uint8_t  rx_ctcss_lo;       /* RX CTCSS/DCS index low byte */
    uint8_t  tx_ctcss_hi;       /* TX CTCSS/DCS index high byte */
    uint8_t  tx_ctcss_lo;       /* TX CTCSS/DCS index low byte */
    uint8_t  signal_code;       /* DTMF group 0-14 */
    uint8_t  ptt_id;            /* 0=OFF, 1=BOT, 2=EOT, 3=BOTH */
    uint8_t  power_scramble;    /* [3:0]=power, [7:4]=scramble */
    uint8_t  flags;             /* [0]=rxmod, [1]=txen, [2]=scan, [3]=busy,
                                   [5:4]=encry, [6]=narrow */
    uint8_t  reserved[4];       /* bytes 16-19 */
    uint8_t  name[12];          /* Channel name ASCII, offset 0x14 (20) */
} channel_record_t;

/* VFO config: 0x008000 (3 VFOs x 32 bytes each) -------------------- */
#define FLASH_ADDR_VFO          0x008000
#define FLASH_ADDR_VFO_A        0x008000    /* VFO A config (16B) + settings (16B) */
#define FLASH_ADDR_VFO_A_SET    0x008010
#define FLASH_ADDR_VFO_B        0x008020    /* VFO B config */
#define FLASH_ADDR_VFO_B_SET    0x008030
#define FLASH_ADDR_VFO_C        0x008040    /* VFO C config */
#define FLASH_ADDR_VFO_C_SET    0x008050
#define VFO_COUNT               3

/*
 * VFO record (32 bytes) - DIFFERENT freq encoding from channels:
 *   +0..7   RX freq: 8 digit-per-byte (NNN.NNNNN MHz as digits)
 *   +8..9   RX CTCSS/DCS index (hi, lo)
 *   +10..11 TX CTCSS/DCS index (hi, lo)
 *   +12..15 Additional fields
 *
 * Settings at +16:
 *   +16 [3:0]=power, [7:4]=scramble
 *   +17 [0]=rxmod, [1]=narrow, [5:4]=encryption
 *   +18 band index (0=VHF, 1=UHF)
 *   +19 [3:0]=step frequency index
 *   +20..26 TX offset freq: 7 digit-per-byte (NNN.NNNN MHz)
 */
typedef struct __attribute__((packed)) {
    uint8_t  rx_freq_digits[8];  /* Digit-per-byte: [1,4,7,2,6,5,0,0] = 147.26500 */
    uint8_t  rx_ctcss_hi;
    uint8_t  rx_ctcss_lo;
    uint8_t  tx_ctcss_hi;
    uint8_t  tx_ctcss_lo;
    uint8_t  signal_code;
    uint8_t  ptt_id;
    uint8_t  power_scramble;
    uint8_t  flags;
    uint8_t  power_scramble2;    /* Settings +0 */
    uint8_t  mode_flags;         /* Settings +1 */
    uint8_t  band_index;         /* Settings +2 */
    uint8_t  step_freq;          /* Settings +3 [3:0] */
    uint8_t  offset_digits[7];   /* TX offset freq digit-per-byte */
    uint8_t  reserved[5];
} vfo_record_t;

/* System settings: 0x009000 (80+ bytes across 5 blocks) ------------- */
#define FLASH_ADDR_SETTINGS     0x009000
#define FLASH_ADDR_SETTINGS_0   0x009000    /* Squelch, PSM, VOX, backlight, etc */
#define FLASH_ADDR_SETTINGS_1   0x009010    /* Auto-lock, alarm, STE, FM, keys */
#define FLASH_ADDR_SETTINGS_2   0x009020    /* VOX delay, menu exit, side keys */
#define FLASH_ADDR_SETTINGS_3   0x009030    /* AB-UV, TX spk, numkey long-press */
#define FLASH_ADDR_SETTINGS_4   0x009040    /* Numkey 5-9 long-press */
#define SETTINGS_TOTAL_SIZE     80

/* Extended config: 0x00A000 ----------------------------------------- */
#define FLASH_ADDR_DTMF         0x00A000    /* DTMF contacts + PTT config */
#define FLASH_ADDR_SI4732       0x00B000    /* FM/AM/SSB channels + config */
/* Zone names live at 0x00C000. Confirmed by dumping a physical RT-950 Pro on
 * V0.29: 0x00C000 holds the ten OEM default names "ZoneOne".."ZoneTen" at a
 * 16-byte pitch, 0xFF-padded, with 0x00C0A0 onward erased.
 *
 * This was briefly changed to 0xA200 and that change was WRONG. Two mistakes
 * compounded:
 *
 *   1. A dump region had been hand-labelled "DTMF/modulation" at 0x00C000.
 *      That label was a guess, but it was later treated as established fact,
 *      which ruled out the correct address on no evidence at all.
 *   2. Radtel's RT-900 source really does declare BANK_NAME_ADDR 0xA200 -- but
 *      the RT-900 is a different radio (BT32F0x, Cortex-M0) and does not share
 *      this layout. On the RT-950, 0xA200 is erased.
 *
 * The RT-900 source is a good guide to record STRUCTURE -- CHAN_SIZE 32, name
 * at offset 20, 12 bytes -- all of which does match. It is NOT authoritative
 * for absolute flash addresses; check those against a dump.
 *
 * Stride is 16 bytes, of which the first 12 hold text. The RT-900 header says
 * the same ("supports 12 bytes, stored in 16") and the dump agrees. */
#define FLASH_ADDR_ZONE_NAMES   0x00C000    /* 10 zone names, 16-byte stride */
#define FLASH_ZONE_NAME_STRIDE  16          /* slot pitch */
#define FLASH_ZONE_NAME_SIZE    12          /* bytes of each slot used for text */
#define FLASH_ZONE_MAX          10          /* ten default names present */
#define FLASH_ADDR_FM_NAMES     0x00D010    /* 15 FM channel names x 16B */
#define FLASH_ADDR_AM_NAMES     0x00D110    /* 15 AM channel names x 16B */
#define FLASH_ADDR_SSB_NAMES    0x00D210    /* 15 SSB channel names x 16B */
#define FLASH_ADDR_EXT_END      0x00D300    /* End of CPS-accessible extended */

/* APRS / GPS config: 0x00FFFF --------------------------------------- */
#define FLASH_ADDR_APRS         0x00FFFF    /* APRS switch, GPS, units, coords */
#define FLASH_ADDR_APRS_EXT     0x01000F    /* SSID, routing, symbol, priority */
#define FLASH_ADDR_APRS_BEACON  0x01001F    /* Beacon TX, MIC-E, TNC, fwd */
#define FLASH_ADDR_APRS_ROUTE   0x01002F    /* Custom routing SSIDs */
#define FLASH_ADDR_APRS_MSG     0x01003F    /* Custom messages */
#define FLASH_ADDR_APRS_MISC    0x01006F    /* TX data reporting, beacon popup */
#define FLASH_ADDR_APRS_END     0x01007F    /* End of APRS config */

/* Firmware-internal (NOT exposed to CPS/BLE) ------------------------ */
#define FLASH_ADDR_VFOSEL       0x00E000    /* VFO/channel select (WL) */
#define FLASH_ADDR_CALIBRATION  0x00F000    /* Calibration (fixed, factory) */
#define FLASH_CAL_SIZE          0x300       /* ~768 bytes used */
#define FLASH_CAL_FLAG_OFFSET   0x0E0       /* 0xF0E0: !=0xFF = programmed */
#define FLASH_ADDR_SYSCFG       0x010000    /* System config (WL, internal) */
/* VFO config wear-levelling sector.
 *
 * 0x008000, not 0x009000. Located by setting three known frequencies on the
 * radio (146.520, 446.025, 462.650) and scanning flash for their byte
 * patterns: every hit lands in 0x0081D8-0x008BCC, and 0x009000 holds the
 * system settings instead. The slot arithmetic then closes exactly --
 * 0x008000 + 0x10 + 30 * 98 = 0x8B8C, which is where VFO A's frequency
 * actually is, with the bitmap showing 30 slots used. */
#define FLASH_ADDR_VFOCFG       0x008000
#define FLASH_ADDR_EXTCFG       0x00B000    /* Extended config WL (OEM: 0xB000) */
#define FLASH_ADDR_CONTACTS     0x011000    /* Contact/DTMF names (WL) */
/* WL record sizes and slot counts are in spi_flash.h */

/* Boot splash / logo: 0x090000 -------------------------------------- */
#define FLASH_ADDR_SPLASH       0x090000
#define FLASH_SPLASH_BLOCK      0x3C00      /* 15360 bytes per block */

/* Font tables (read-only, factory) ---------------------------------- */
#define FLASH_ADDR_FONT_ASCII_L 0x15C000    /* Large ASCII (39 B/glyph) V0.27 @ 0x08025826 */
#define FLASH_ADDR_FONT_CJK_S   0x15CF00   /* Small CJK (32 B/glyph) V0.27 lit @ 0x080258A0 */
#define FLASH_ADDR_FONT_CJK_T   0x1986C0   /* Tiny CJK (16 B/glyph) V0.27 lit @ 0x08025974 */
#define FLASH_ADDR_FONT_CJK_M   0x199E80   /* Medium CJK (24 B/glyph) V0.27 lit @ 0x08025820 */
#define FLASH_ADDR_FONT_ASCII_M 0x1C3C40   /* Medium ASCII (12 B/glyph) V0.27 lit @ 0x0802592C */
#define FLASH_ADDR_FONT_DISPLAY 0x1D35C8   /* Display font (192 B/glyph) V0.27 lit @ 0x080147C8 */
#define FLASH_ADDR_FONT_DISP_ALT 0x1D4090  /* Alternate display V0.27 lit @ 0x080147CC */

/* Wear-leveling parameters ------------------------------------------ */
#define WL_VALID_MARKER         0xA5        /* Marks valid WL entry */

/* API --------------------------------------------------------------- */

/* Channel frequency: packed BCD (4 bytes, LE digit order, value = Hz/10) */
uint32_t channel_freq_decode(const uint8_t bcd[4]);
void     channel_freq_encode(uint32_t hz, uint8_t bcd[4]);

/* VFO frequency: digit-per-byte (8 bytes, NNN.NNNNN MHz) */
uint32_t vfo_freq_decode(const uint8_t digits[8]);
void     vfo_freq_encode(uint32_t hz, uint8_t digits[8]);

/* Read a channel record from flash */
int flash_read_channel(uint16_t ch_num, channel_record_t *ch);

/* Write a channel record to flash (handles sector erase + rewrite) */
int flash_write_channel(uint16_t ch_num, const channel_record_t *ch);

/* Read/write VFO records (3 VFOs at 0x008000) */
int flash_read_vfo(uint8_t vfo_idx, vfo_record_t *vfo);
int flash_write_vfo(uint8_t vfo_idx, const vfo_record_t *vfo);

/* Read calibration data (up to FLASH_CAL_SIZE bytes) */
int flash_read_calibration(uint8_t *buf, uint16_t len);

/* Read system settings (from SETTINGS at 0x9000) */
int flash_read_settings(uint8_t *buf, uint16_t len);

/* Write system settings (erase + write at 0x9000) */
int flash_write_settings(const uint8_t *buf, uint16_t len);

#endif /* DRIVERS_FLASH_LAYOUT_H */
