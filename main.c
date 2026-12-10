/*
 * GBA MTG Cube Drafter — engine v1.2
 *
 * v1.1: double buffered drawing (no black flash), pause menu with pool viewer,
 *       two-line name/type wrapping, PSG soundtrack and sound effects.
 * v1.3: retro fantasy dressing — candlelit parchment palette, bronze framed panels with
 *       gold corner studs, diamond rules, and a modal (Dorian) melody over a D drone.
 * v1.2: long card text scrolls instead of being clipped. The builder now appends a
 *       text block (per-card offset + full oracle text) after the art, so a card's
 *       whole text is available; the header's fourth word holds that block's offset.
 *       SELECT opens the text view, L/R scroll it. Payloads without the block still
 *       work: the engine falls back to the 143-character inline rules field.
 */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "cube_format.h"
#include "font5x7.h"

/* ---------------------------------------------------------------- hardware */

#define REG_DISPCNT   (*(volatile uint32_t*)0x04000000)
#define REG_VCOUNT    (*(volatile uint16_t*)0x04000006)
#define REG_KEYINPUT  (*(volatile uint16_t*)0x04000130)
#define SRAM          ((volatile uint8_t*)0x0E000000)

#define REG_DMA3SAD   (*(volatile uint32_t*)0x040000D4)
#define REG_DMA3DAD   (*(volatile uint32_t*)0x040000D8)
#define REG_DMA3CNT   (*(volatile uint32_t*)0x040000DC)

#define REG_SOUND1CNT_L (*(volatile uint16_t*)0x04000060)
#define REG_SOUND1CNT_H (*(volatile uint16_t*)0x04000062)
#define REG_SOUND1CNT_X (*(volatile uint16_t*)0x04000064)
#define REG_SOUND2CNT_L (*(volatile uint16_t*)0x04000068)
#define REG_SOUND2CNT_X (*(volatile uint16_t*)0x0400006C)
#define REG_SOUND3CNT_L (*(volatile uint16_t*)0x04000070)
#define REG_SOUND3CNT_H (*(volatile uint16_t*)0x04000072)
#define REG_SOUND3CNT_X (*(volatile uint16_t*)0x04000074)
#define REG_SOUND4CNT_L (*(volatile uint16_t*)0x04000078)
#define REG_SOUND4CNT_X (*(volatile uint16_t*)0x0400007C)
#define REG_SOUNDCNT_L  (*(volatile uint16_t*)0x04000080)
#define REG_SOUNDCNT_H  (*(volatile uint16_t*)0x04000082)
#define REG_SOUNDCNT_X  (*(volatile uint16_t*)0x04000084)
#define REG_SOUNDBIAS   (*(volatile uint16_t*)0x04000088)
#define WAVE_RAM        ((volatile uint16_t*)0x04000090)

#define MODE_3        0x0003
#define BG2_ENABLE    0x0400
#define SCREEN_W      240
#define SCREEN_H      160
#define FRAME_PIXELS  (SCREEN_W * SCREEN_H)

#define KEY_A         0x0001
#define KEY_B         0x0002
#define KEY_SELECT    0x0004
#define KEY_START     0x0008
#define KEY_RIGHT     0x0010
#define KEY_LEFT      0x0020
#define KEY_UP        0x0040
#define KEY_DOWN      0x0080
#define KEY_R         0x0100
#define KEY_L         0x0200

#define RGB15(r,g,b)  ((uint16_t)(((r)&31) | (((g)&31)<<5) | (((b)&31)<<10)))

/* UI palette — candlelit tavern: midnight ground, leather panels, bronze frames, gold ink */
#define COL_BG        RGB15(2, 2, 5)
#define COL_PANEL     RGB15(5, 4, 8)
#define COL_BORDER    RGB15(14, 10, 5)
#define COL_INNER     RGB15(8, 6, 11)
#define COL_HILITE    RGB15(11, 8, 16)
#define COL_TEXT      RGB15(30, 28, 21)
#define COL_MUTED     RGB15(15, 13, 11)
#define COL_ACCENT    RGB15(31, 23, 7)
#define COL_GREEN     RGB15(11, 24, 10)
#define COL_RED       RGB15(26, 6, 6)

/* MTG colors */
#define COL_W         RGB15(30, 29, 24)
#define COL_U         RGB15(6, 16, 30)
#define COL_B         RGB15(14, 10, 18)
#define COL_R         RGB15(28, 8, 6)
#define COL_G         RGB15(6, 22, 10)
#define COL_GOLD      RGB15(28, 22, 6)
#define COL_COLORLESS RGB15(18, 19, 21)

/* ------------------------------------------------------------ save format */

#define SAVE_MAGIC    0x4D544731 /* "MTG1" */
#define MAX_SAVES     12

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seed;
    uint16_t pool_ids[MAX_POOL_SIZE];
    uint8_t  maindeck[MAX_POOL_SIZE];
    uint8_t  basics[5];
    uint8_t  pool_count;
    uint8_t  reserved[2];
} SavedDraft;

/* ------------------------------------------------------------------ cube */

static const CubeHeader* g_hdr = (const CubeHeader*)CUBE_DATA_ROM_ADDR;
static const CubeCard*   g_cards = (const CubeCard*)(CUBE_DATA_ROM_ADDR + sizeof(CubeHeader));
static const uint8_t*    g_synergy = 0;
static const uint16_t*   g_art_base = 0;
static const uint32_t*   g_text_index = 0;
static const char*       g_text_pool = 0;
static int               g_data_valid = 0;

/* ----------------------------------------------------------------- input */

static uint16_t g_keys_curr = 0, g_keys_prev = 0;

static inline void poll_keys(void) {
    g_keys_prev = g_keys_curr;
    g_keys_curr = (~REG_KEYINPUT) & 0x03FF;
}
static inline int key_hit(uint16_t mask) {
    return (g_keys_curr & mask) && !(g_keys_prev & mask);
}

/* --------------------------------------------------------- framebuffering */

/*
 * Mode 3 has a single page, so clearing it directly on every input made the screen
 * blink black for a frame. Everything is composed here instead and pushed to VRAM by
 * DMA at the start of VBlank, which is also where the audio tick runs.
 */
/* 240x160x2 is 75 KB — far past the 32 KB of IWRAM — so the frame buffer lives in EWRAM. */
#define g_fb ((uint16_t*)0x02000000)

static void wait_vblank(void) {
    while (REG_VCOUNT >= 160);
    while (REG_VCOUNT < 160);
}

static void audio_frame(void);

static void present(void) {
    wait_vblank();
    REG_DMA3SAD = (uint32_t)(uintptr_t)g_fb;
    REG_DMA3DAD = 0x06000000;
    /* Bit 26 selects 32-bit transfers. Without it the count is read as halfwords, so
       only half the frame reaches VRAM and the lower half of the screen stays black. */
    REG_DMA3CNT = (FRAME_PIXELS / 2) | 0x04000000u | 0x80000000u;
    audio_frame();
}

static void wait_frames(int frames) {
    for (int i = 0; i < frames; i++) present();
}

/* -------------------------------------------------------------- drawing */

static void fill_rect(int x, int y, int w, int h, uint16_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    for (int row = y; row < y + h; row++) {
        uint16_t* dst = &g_fb[row * SCREEN_W + x];
        for (int colx = 0; colx < w; colx++) dst[colx] = col;
    }
}

/* A three-pixel diamond, the rune used to mark rules and headings. */
static void draw_diamond(int x, int y, uint16_t col) {
    fill_rect(x + 1, y, 1, 1, col);
    fill_rect(x, y + 1, 3, 1, col);
    fill_rect(x + 1, y + 2, 1, 1, col);
}

/* A thin rule with a diamond set into its middle. */
static void draw_rule(int x, int y, int w) {
    fill_rect(x, y, w, 1, COL_BORDER);
    draw_diamond(x + w / 2 - 1, y - 1, COL_ACCENT);
}

/* Panels are framed: bronze edge, inner bevel, gold studs at the corners. */
static void draw_box(int x, int y, int w, int h, uint16_t fill, uint16_t border) {
    fill_rect(x, y, w, h, fill);
    fill_rect(x, y, w, 1, border);
    fill_rect(x, y + h - 1, w, 1, border);
    fill_rect(x, y, 1, h, border);
    fill_rect(x + w - 1, y, 1, h, border);
    if (w > 10 && h > 10) {
        fill_rect(x + 1, y + 1, w - 2, 1, COL_INNER);
        fill_rect(x + 1, y + h - 2, w - 2, 1, COL_INNER);
        fill_rect(x + 1, y + 1, 1, h - 2, COL_INNER);
        fill_rect(x + w - 2, y + 1, 1, h - 2, COL_INNER);
        fill_rect(x, y, 2, 2, COL_ACCENT);
        fill_rect(x + w - 2, y, 2, 2, COL_ACCENT);
        fill_rect(x, y + h - 2, 2, 2, COL_ACCENT);
        fill_rect(x + w - 2, y + h - 2, 2, 2, COL_ACCENT);
    }
}

static void draw_char(int x, int y, char c, uint16_t col) {
    if (c < 32 || c > 126) c = '?';
    const uint8_t* g = font5x7[c - 32];
    for (int cx = 0; cx < 5; cx++) {
        if (x + cx >= SCREEN_W || x + cx < 0) continue;
        uint8_t bits = g[cx];
        for (int cy = 0; cy < 7; cy++) {
            if (y + cy >= SCREEN_H || y + cy < 0) continue;
            if (bits & (1 << cy)) {
                g_fb[(y + cy) * SCREEN_W + (x + cx)] = col;
            }
        }
    }
}

static void draw_text(int x, int y, const char* s, uint16_t col, int max_chars) {
    for (int i = 0; s[i] && (max_chars <= 0 || i < max_chars); i++) {
        draw_char(x + i * 6, y, s[i], col);
    }
}

/* Same, but ends a clipped string with ".." so a long name reads as shortened. */
static void draw_text_el(int x, int y, const char* s, uint16_t col, int max_chars) {
    int len = 0;
    while (s[len] && len < max_chars) len++;
    if (!s[len] || max_chars < 4) {
        draw_text(x, y, s, col, max_chars);
        return;
    }
    char buf[64];
    int n = max_chars - 2;
    if (n > 62) n = 62;
    for (int i = 0; i < n; i++) buf[i] = s[i];
    buf[n] = '.';
    buf[n + 1] = '.';
    buf[n + 2] = 0;
    draw_text(x, y, buf, col, max_chars);
}

static void draw_wrapped(int x, int y, int w_chars, int max_lines, const char* s, uint16_t col) {
    int line = 0, col_i = 0;
    for (int i = 0; s[i] && line < max_lines; i++) {
        if (s[i] == '\n') {
            line++;
            col_i = 0;
            continue;
        }
        if (col_i >= w_chars) {
            line++;
            col_i = 0;
            if (line >= max_lines) break;
        }
        draw_char(x + col_i * 6, y + line * 9, s[i], col);
        col_i++;
    }
}

static uint16_t card_color(uint8_t mask) {
    int cnt = 0;
    for (int i = 0; i < 5; i++) if (mask & (1 << i)) cnt++;
    if (cnt == 0) return COL_COLORLESS;
    if (cnt > 1) return COL_GOLD;
    if (mask & 1) return COL_W;
    if (mask & 2) return COL_U;
    if (mask & 4) return COL_B;
    if (mask & 8) return COL_R;
    return COL_G;
}

static void draw_card_art(int x, int y, uint16_t card_id) {
    const CubeCard* c = &g_cards[card_id];
    if (c->art_offset == 0xFFFFFFFF || !g_art_base) {
        draw_box(x, y, ART_W, ART_H, COL_PANEL, COL_BORDER);
        draw_text(x + 24, y + 32, "NO ART", COL_MUTED, 10);
        return;
    }
    const uint16_t* src = (const uint16_t*)((const uint8_t*)g_art_base + c->art_offset);
    for (int row = 0; row < ART_H; row++) {
        uint16_t* dst = &g_fb[(y + row) * SCREEN_W + x];
        const uint16_t* srow = &src[row * ART_W];
        for (int cx = 0; cx < ART_W; cx++) dst[cx] = srow[cx] & 0x7FFF;
    }
}

/* ---------------------------------------------------------------- audio */

#define NOTE_COUNT 40

/* A2 (110 Hz) up to C6, one entry per semitone. */
static const uint16_t NOTE_HZ[NOTE_COUNT] = {
    110, 117, 123, 131, 139, 147, 156, 165, 175, 185,
    196, 208, 220, 233, 247, 262, 277, 294, 311, 330,
    349, 370, 392, 415, 440, 466, 494, 523, 554, 587,
    622, 659, 698, 740, 784, 831, 880, 932, 988, 1047
};
static uint16_t g_note_reg[NOTE_COUNT];

#define MUS_STEPS           64
#define MUS_FRAMES_PER_STEP 8    /* eighth notes, ~133 ms each */
#define ARP_FRAMES          4    /* two arpeggio notes per melody step */
#define NOTE_HOLD           0xFE /* let the previous note ring on */
#define NOTE_REST           0xFF

/*
 * "Embers at the Crossroads" — an original D Dorian tavern loop written for this
 * engine, so there is no third-party music to license: a fiddle melody, a lute
 * arpeggio, a walking bass on the wave channel and a brushed shaker.
 * Notes are held rather than re-struck, so the tune never falls into a silent hole.
 */
static const uint8_t MUS_MELODY[MUS_STEPS] = {
    24, NOTE_HOLD, 22, NOTE_HOLD, 20, 19, 17, NOTE_HOLD,
    19, NOTE_HOLD, 20, NOTE_HOLD, 22, 24, 26, NOTE_HOLD,
    27, NOTE_HOLD, 26, NOTE_HOLD, 24, 22, 20, NOTE_HOLD,
    19, NOTE_HOLD, 17, NOTE_HOLD, NOTE_REST, NOTE_REST, 19, 20,
    29, NOTE_HOLD, 27, NOTE_HOLD, 25, 24, 22, NOTE_HOLD,
    20, NOTE_HOLD, 22, NOTE_HOLD, 24, NOTE_HOLD, 25, 26,
    27, NOTE_HOLD, 26, NOTE_HOLD, 24, 22, 19, NOTE_HOLD,
    20, NOTE_HOLD, 19, NOTE_HOLD, 17, NOTE_HOLD, NOTE_REST, NOTE_REST
};
/* Dm | Dm | Bb | C — root, fifth, octave walking figure. */
static const uint8_t MUS_BASS[MUS_STEPS] = {
    5, NOTE_HOLD, 5, NOTE_HOLD, 12, NOTE_HOLD, 5, NOTE_HOLD,
    5, NOTE_HOLD, 17, NOTE_HOLD, 12, NOTE_HOLD, 5, NOTE_HOLD,
    5, NOTE_HOLD, 5, NOTE_HOLD, 12, NOTE_HOLD, 5, NOTE_HOLD,
    5, NOTE_HOLD, 17, NOTE_HOLD, 12, NOTE_HOLD, 5, NOTE_HOLD,
    1, NOTE_HOLD, 1, NOTE_HOLD, 8, NOTE_HOLD, 1, NOTE_HOLD,
    1, NOTE_HOLD, 13, NOTE_HOLD, 8, NOTE_HOLD, 1, NOTE_HOLD,
    3, NOTE_HOLD, 3, NOTE_HOLD, 10, NOTE_HOLD, 3, NOTE_HOLD,
    3, NOTE_HOLD, 15, NOTE_HOLD, 10, NOTE_HOLD, 3, NOTE_HOLD
};
/* 1 = shaker, 2 = soft frame tap. */
static const uint8_t MUS_DRUM[MUS_STEPS] = {
    2, 0, 1, 0, 1, 0, 1, 0, 2, 0, 1, 0, 1, 0, 1, 0,
    2, 0, 1, 0, 1, 0, 1, 0, 2, 0, 1, 0, 1, 0, 1, 0,
    2, 0, 1, 0, 1, 0, 1, 0, 2, 0, 1, 0, 1, 0, 1, 0,
    2, 0, 1, 0, 1, 0, 1, 0, 2, 0, 1, 0, 1, 1, 1, 1
};
/* Chord tones per bar, arpeggiated on channel 2. */
static const uint8_t CHORD_TONES[4][3] = {
    { 17, 20, 24 },  /* Dm */
    { 17, 20, 24 },  /* Dm */
    { 13, 17, 22 },  /* Bb */
    { 15, 19, 22 }   /* C  */
};

static int g_mus_step = 0;
static int g_mus_tick = 0;
static int g_arp_i = 0;
static int g_arp_tick = 0;

/* Sound effects play on channel 2, which the soundtrack leaves free. */
static const uint8_t SFX_PICK[3] = { 27, 31, 36 };
static const uint8_t SFX_MOVE[1] = { 31 };
static const uint8_t SFX_OK[2]   = { 24, 31 };

static const uint8_t* g_sfx_notes = 0;
static int g_sfx_len = 0;
static int g_sfx_i = 0;
static int g_sfx_timer = 0;
static uint8_t g_sfx_vol = 10;

static void audio_init(void) {
    for (int i = 0; i < NOTE_COUNT; i++) {
        uint32_t hz = NOTE_HZ[i];
        g_note_reg[i] = (uint16_t)(2048u - (131072u / hz));
    }
    REG_SOUNDCNT_X  = 0x0080;            /* master on */
    REG_SOUNDCNT_L  = 0x7F7F;            /* all four PSG channels, full volume L+R */
    REG_SOUNDCNT_H  = 0x0002;            /* PSG ratio 100% */
    REG_SOUNDBIAS   = 0x0200;
    REG_SOUND1CNT_L = 0x0000;            /* no sweep */
    REG_SOUND2CNT_L = 0x0000;
    REG_SOUND3CNT_L = 0x0000;            /* one bank, 32 samples, 4-bit */
    REG_SOUND3CNT_H = 0x2000;            /* wave volume 100% */
    /* Triangle wave in wave RAM (32 four-bit samples). */
    WAVE_RAM[0] = 0x69CF; WAVE_RAM[1] = 0x6303;
    WAVE_RAM[2] = 0x69CF; WAVE_RAM[3] = 0x6303;
    WAVE_RAM[4] = 0x69CF; WAVE_RAM[5] = 0x6303;
    WAVE_RAM[6] = 0x69CF; WAVE_RAM[7] = 0x6303;
}

static void sfx_play(const uint8_t* notes, int len, uint8_t vol) {
    g_sfx_notes = notes;
    g_sfx_len = len;
    g_sfx_i = 0;
    g_sfx_timer = 0;
    g_sfx_vol = vol;
}

static void sfx_move(void) { sfx_play(SFX_MOVE, 1, 7); }
static void sfx_ok(void)   { sfx_play(SFX_OK, 2, 10); }
static void sfx_pick(void) { sfx_play(SFX_PICK, 3, 12); }

static void arp_note(void) {
    int bar = g_mus_step / 16;
    if (bar > 3) bar = 3;
    uint8_t n = CHORD_TONES[bar][g_arp_i % 3];
    REG_SOUND2CNT_L = (uint16_t)((5 << 12) | (1 << 6)); /* vol 5, 25% duty, sustained */
    REG_SOUND2CNT_X = (uint16_t)(g_note_reg[n] | 0x8000);
}

/*
 * The button blips share channel 2 with the lute, so while a blip plays the
 * arpeggio steps aside and is restruck the instant the blip ends (see sfx_tick).
 */
static void arp_tick(void) {
    if (g_sfx_notes) return;
    if (++g_arp_tick < ARP_FRAMES) return;
    g_arp_tick = 0;
    g_arp_i++;
    arp_note();
}

static void drum_hit(uint8_t kind) {
    if (kind == 1) {                     /* brushed shaker */
        REG_SOUND4CNT_L = (uint16_t)((4 << 12) | (2 << 8));
        REG_SOUND4CNT_X = (uint16_t)(0x8000 | (1 << 4) | 4);
    } else {                             /* soft frame tap */
        REG_SOUND4CNT_L = (uint16_t)((8 << 12) | (3 << 8));
        REG_SOUND4CNT_X = (uint16_t)(0x8000 | (5 << 4) | 2);
    }
}

static void music_tick(void) {
    if (++g_mus_tick >= MUS_FRAMES_PER_STEP) {
        g_mus_tick = 0;
        int s = g_mus_step;
        g_mus_step = (g_mus_step + 1) % MUS_STEPS;

        /*
         * Step time 0 means "no decay": the note holds at full volume until the next
         * one is struck. A redraw that spills past a frame can no longer open a gap
         * of silence in the tune, which is what the old decaying envelope did.
         */
        uint8_t m = MUS_MELODY[s];
        if (m == NOTE_REST) {
            REG_SOUND1CNT_H = 0;
        } else if (m != NOTE_HOLD) {
            REG_SOUND1CNT_H = (uint16_t)((8 << 12) | (2 << 6));
            REG_SOUND1CNT_X = (uint16_t)(g_note_reg[m] | 0x8000);
        }

        uint8_t b = MUS_BASS[s];
        if (b != NOTE_HOLD && b != NOTE_REST) {
            REG_SOUND3CNT_X = (uint16_t)(g_note_reg[b] | 0x8000);
        }

        if (MUS_DRUM[s]) drum_hit(MUS_DRUM[s]);
    }
    arp_tick();
}

static void sfx_tick(void) {
    if (!g_sfx_notes) return;
    if (g_sfx_timer > 0) { g_sfx_timer--; return; }
    if (g_sfx_i >= g_sfx_len) {
        g_sfx_notes = 0;
        g_arp_tick = 0;
        arp_note(); /* hand channel 2 straight back to the lute */
        return;
    }
    REG_SOUND2CNT_L = (uint16_t)((g_sfx_vol << 12) | (1 << 8) | (1 << 6));
    REG_SOUND2CNT_X = (uint16_t)(g_note_reg[g_sfx_notes[g_sfx_i]] | 0x8000);
    g_sfx_i++;
    g_sfx_timer = 3;
}

static void audio_frame(void) {
    music_tick();
    sfx_tick();
}

/* ------------------------------------------------------------------ rng */

static uint32_t g_rng_state = 0x12345678;
static uint32_t rng_next(void) {
    uint32_t x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng_state = x ? x : 0xCAFEBABE;
    return g_rng_state;
}

/* ----------------------------------------------------------------- sram */

static void sram_read(uint32_t offset, void* dst, uint32_t len) {
    uint8_t* d = (uint8_t*)dst;
    for (uint32_t i = 0; i < len; i++) d[i] = SRAM[offset + i];
}
static void sram_write(uint32_t offset, const void* src, uint32_t len) {
    const uint8_t* s = (const uint8_t*)src;
    for (uint32_t i = 0; i < len; i++) SRAM[offset + i] = s[i];
}

/* ---------------------------------------------------------- draft state */

static uint16_t g_packs[NUM_PACKS][NUM_SEATS][MAX_PACK_SIZE];
static uint8_t  g_pack_counts[NUM_PACKS][NUM_SEATS];
static uint16_t g_seat_pools[NUM_SEATS][MAX_POOL_SIZE];
static uint8_t  g_seat_pool_counts[NUM_SEATS];
static uint32_t g_current_seed = 0x1337BEEF;

static uint8_t  g_maindeck[MAX_POOL_SIZE];
static uint8_t  g_basics[5];

static void init_cube_pointers(void) {
    if (memcmp(g_hdr->magic, CUBE_MAGIC, 15) == 0 &&
        g_hdr->card_count > 0 && g_hdr->card_count <= MAX_CUBE_CARDS) {
        g_data_valid = 1;
        uint32_t cards_bytes = g_hdr->card_count * sizeof(CubeCard);
        uint32_t syn_offset = sizeof(CubeHeader) + cards_bytes;
        g_synergy = (const uint8_t*)(CUBE_DATA_ROM_ADDR + syn_offset);
        uint32_t syn_bytes = g_hdr->card_count * g_hdr->card_count;
        uint32_t syn_padded = (syn_bytes + 3) & ~3u;
        g_art_base = (const uint16_t*)(CUBE_DATA_ROM_ADDR + syn_offset + syn_padded);
        /* Optional long-text block: per-card offset (0xFFFFFFFF = use inline rules). */
        if (g_hdr->flags != 0) {
            g_text_index = (const uint32_t*)(CUBE_DATA_ROM_ADDR + g_hdr->flags);
            g_text_pool = (const char*)(g_text_index + g_hdr->card_count);
        }
    }
}

static void start_new_draft(uint32_t seed) {
    g_current_seed = seed;
    g_rng_state = seed;
    uint16_t deck[MAX_CUBE_CARDS];
    uint32_t n = g_hdr->card_count;
    for (uint32_t i = 0; i < n; i++) deck[i] = (uint16_t)i;
    for (uint32_t i = n - 1; i > 0; i--) {
        uint32_t j = rng_next() % (i + 1);
        uint16_t tmp = deck[i]; deck[i] = deck[j]; deck[j] = tmp;
    }
    uint32_t idx = 0;
    uint32_t psize = g_hdr->pack_size;
    if (psize > MAX_PACK_SIZE) psize = MAX_PACK_SIZE;
    for (int p = 0; p < NUM_PACKS; p++) {
        for (int s = 0; s < NUM_SEATS; s++) {
            g_pack_counts[p][s] = (uint8_t)psize;
            for (uint32_t c = 0; c < psize; c++) {
                g_packs[p][s][c] = deck[idx % n];
                idx++;
            }
        }
    }
    for (int s = 0; s < NUM_SEATS; s++) g_seat_pool_counts[s] = 0;
    memset(g_maindeck, 1, sizeof(g_maindeck));
    memset(g_basics, 0, sizeof(g_basics));
}

static void bot_pick_card(int pack_idx, int seat, int pack_holder) {
    uint8_t cnt = g_pack_counts[pack_idx][pack_holder];
    if (cnt == 0) return;

    int best_i = 0;
    int32_t best_score = -1000000;
    uint8_t pool_cnt = g_seat_pool_counts[seat];
    uint32_t ncards = g_hdr->card_count;

    int color_counts[5] = {0, 0, 0, 0, 0};
    for (int p = 0; p < pool_cnt; p++) {
        uint8_t cm = g_cards[g_seat_pools[seat][p]].colors;
        for (int c = 0; c < 5; c++) if (cm & (1 << c)) color_counts[c]++;
    }

    for (int i = 0; i < cnt; i++) {
        uint16_t cid = g_packs[pack_idx][pack_holder][i];
        int32_t score = (int32_t)g_cards[cid].base_rating * 4;
        for (int p = 0; p < pool_cnt; p++) {
            uint16_t pid = g_seat_pools[seat][p];
            score += (int32_t)g_synergy[cid * ncards + pid];
        }
        uint8_t cm = g_cards[cid].colors;
        for (int c = 0; c < 5; c++) {
            if (cm & (1 << c)) score += color_counts[c] * 12;
        }
        if (score > best_score) {
            best_score = score;
            best_i = i;
        }
    }

    uint16_t picked = g_packs[pack_idx][pack_holder][best_i];
    g_seat_pools[seat][g_seat_pool_counts[seat]++] = picked;
    for (int i = best_i; i < cnt - 1; i++) {
        g_packs[pack_idx][pack_holder][i] = g_packs[pack_idx][pack_holder][i + 1];
    }
    g_pack_counts[pack_idx][pack_holder]--;
}

/* ------------------------------------------------------------ card text */

#define TEXT_VISIBLE   10
#define TEXT_BUF_MAX   768
#define TEXT_LINES_MAX 96

static char     g_text_buf[TEXT_BUF_MAX];
static uint16_t g_text_line[TEXT_LINES_MAX];
static int      g_text_lines = 0;

/** Full rules text for a card: the appended block when present, else the inline field. */
static const char* card_text(uint16_t id) {
    if (g_text_index && g_text_pool) {
        uint32_t off = g_text_index[id];
        if (off != 0xFFFFFFFFu && off < 0x10000u) return g_text_pool + off;
    }
    return g_cards[id].rules;
}

/**
 * Word-wraps a card's text into g_text_line / g_text_buf, so the text view can show any
 * slice of it. Breaks on '\n' (ability boundaries) and at the last space that fits.
 */
static int layout_text(const char* s, int width) {
    int lines = 0, len = 0;
    g_text_lines = 0;
    if (!s) return 0;

    while (*s && lines < TEXT_LINES_MAX && len < TEXT_BUF_MAX - 2) {
        const char* p = s;
        int col = 0, last_space = -1, used = 0;

        while (p[used] && p[used] != '\n' && col < width) {
            if (p[used] == ' ') last_space = used;
            used++;
            col++;
        }
        if (p[used] && p[used] != '\n' && last_space > 0) used = last_space;

        g_text_line[lines] = (uint16_t)len;
        for (int i = 0; i < used && len < TEXT_BUF_MAX - 1; i++) g_text_buf[len++] = p[i];
        g_text_buf[len++] = 0;
        lines++;

        s = p + used;
        while (*s == ' ') s++;
        if (*s == '\n') s++;
    }
    g_text_lines = lines;
    return lines;
}

/** Keeps a scroll offset inside the current card's text. */
static int clamp_scroll(uint16_t id, int scroll) {
    layout_text(card_text(id), 16);
    int max = g_text_lines > TEXT_VISIBLE ? g_text_lines - TEXT_VISIBLE : 0;
    if (scroll > max) scroll = max;
    if (scroll < 0) scroll = 0;
    return scroll;
}

/* ------------------------------------------------------- shared panels */

/*
 * The card preview panel (x 134..238). Name and type line wrap over two lines, and the
 * text view scrolls with L/R so nothing is clipped at the panel edge.
 */
static void draw_card_panel(uint16_t card_id, int show_rules, int scroll, const char* hint) {
    const CubeCard* c = &g_cards[card_id];
    draw_box(134, 17, 104, 141, COL_PANEL, COL_BORDER);

    if (!show_rules) {
        draw_card_art(138, 20, card_id);
        draw_wrapped(138, 94, 16, 2, c->name, COL_ACCENT);
        draw_text(138, 113, c->mana_cost, COL_TEXT, 16);
        draw_wrapped(138, 122, 16, 2, c->type_line, COL_MUTED);
        if (c->pt[0]) draw_text(138, 141, c->pt, COL_GREEN, 8);
        draw_text(138, 149, hint, COL_MUTED, 16);
        return;
    }

    draw_wrapped(138, 21, 16, 2, c->name, COL_ACCENT);
    draw_text(138, 40, c->mana_cost, COL_TEXT, 16);

    layout_text(card_text(card_id), 16);
    int max_scroll = g_text_lines > TEXT_VISIBLE ? g_text_lines - TEXT_VISIBLE : 0;
    if (scroll > max_scroll) scroll = max_scroll;
    if (scroll < 0) scroll = 0;

    for (int i = 0; i < TEXT_VISIBLE && (scroll + i) < g_text_lines; i++) {
        draw_text(138, 50 + i * 9, g_text_buf + g_text_line[scroll + i], COL_TEXT, 16);
    }

    if (g_text_lines > TEXT_VISIBLE) {
        const int track_y = 50, track_h = 90;
        int bar_h = track_h * TEXT_VISIBLE / g_text_lines;
        if (bar_h < 4) bar_h = 4;
        int bar_y = track_y + (track_h - bar_h) * scroll / (g_text_lines - TEXT_VISIBLE);
        fill_rect(235, track_y, 1, track_h, COL_BORDER);
        fill_rect(234, bar_y, 2, bar_h, COL_ACCENT);
        char page[24];
        snprintf(page, sizeof(page), "[L/R]%d/%d", scroll + 1, g_text_lines);
        draw_text(138, 149, page, COL_MUTED, 16);
    } else {
        draw_text(138, 149, "[SEL]Art", COL_MUTED, 16);
    }
}

/* Pool list, shared by the in-draft viewer and the deckbuilder. */
static void draw_pool_list(int cursor, int with_marks) {
    int cnt = g_seat_pool_counts[0];
    int scroll = (cursor > 13) ? cursor - 13 : 0;
    draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
    for (int i = 0; i < 14 && (scroll + i) < cnt; i++) {
        int idx = scroll + i;
        uint16_t cid = g_seat_pools[0][idx];
        int ry = 20 + i * 9;
        if (idx == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
        if (with_marks) {
            draw_text(5, ry, g_maindeck[idx] ? "*" : " ", COL_GREEN, 1);
            fill_rect(12, ry + 1, 4, 5, card_color(g_cards[cid].colors));
            draw_text_el(18, ry, g_cards[cid].name,
                         g_maindeck[idx] ? COL_TEXT : COL_MUTED, 18);
        } else {
            fill_rect(5, ry + 1, 4, 5, card_color(g_cards[cid].colors));
            draw_text_el(11, ry, g_cards[cid].name,
                         idx == cursor ? COL_ACCENT : COL_TEXT, 19);
        }
    }
}

/* --------------------------------------------------------- pool viewer */

static void run_pool_view(void) {
    int cursor = 0;
    int show_rules = 0;
    int scroll = 0;
    int dirty = 1;

    while (1) {
        poll_keys();
        int cnt = g_seat_pool_counts[0];

        if (key_hit(KEY_UP) && cursor > 0) { cursor--; scroll = 0; dirty = 1; sfx_move(); }
        if (key_hit(KEY_DOWN) && cursor < cnt - 1) { cursor++; scroll = 0; dirty = 1; sfx_move(); }
        if (key_hit(KEY_SELECT)) { show_rules = !show_rules; scroll = 0; dirty = 1; sfx_move(); }
        if (show_rules && cnt > 0) {
            if (key_hit(KEY_R)) { scroll += 5; scroll = clamp_scroll(g_seat_pools[0][cursor], scroll); dirty = 1; sfx_move(); }
            if (key_hit(KEY_L)) { scroll -= 5; scroll = clamp_scroll(g_seat_pools[0][cursor], scroll); dirty = 1; sfx_move(); }
        }
        if (key_hit(KEY_B) || key_hit(KEY_START)) { sfx_move(); return; }

        if (dirty) {
            dirty = 0;
            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

            char hdr[64];
            snprintf(hdr, sizeof(hdr), "POOL %d/%d  [B]Back", cnt, MAX_POOL_SIZE);
            draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
            draw_text(6, 5, hdr, COL_ACCENT, 38);

            if (cnt == 0) {
                draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
                draw_text(14, 80, "Nothing picked yet", COL_MUTED, 18);
            } else {
                draw_pool_list(cursor, 0);
                draw_card_panel(g_seat_pools[0][cursor], show_rules, scroll, "[SEL]Text [B]Back");
            }
        }
        present();
    }
}

/* --------------------------------------------------------- pause menu */

/* 0 = resume, 1 = view pool, 2 = abandon */
static int run_pause_menu(void) {
    const char* items[3] = { "Resume Draft", "View Pool", "Abandon Draft" };
    int sel = 0;
    int dirty = 1;

    while (1) {
        poll_keys();

        if (key_hit(KEY_UP) && sel > 0) { sel--; dirty = 1; sfx_move(); }
        if (key_hit(KEY_DOWN) && sel < 2) { sel++; dirty = 1; sfx_move(); }
        if (key_hit(KEY_B)) { sfx_move(); return 0; }
        if (key_hit(KEY_A) || key_hit(KEY_START)) {
            sfx_ok();
            return sel;
        }

        if (dirty) {
            dirty = 0;
            /* Drawn over the draft screen still in the framebuffer. */
            draw_box(40, 44, 160, 74, COL_PANEL, COL_ACCENT);
            draw_text(58, 50, "PAUSED", COL_ACCENT, 10);
            for (int i = 0; i < 3; i++) {
                int ry = 68 + i * 14;
                if (i == sel) fill_rect(46, ry - 3, 148, 12, COL_HILITE);
                draw_text(54, ry, items[i], i == sel ? COL_ACCENT : COL_TEXT, 22);
            }
            draw_text(48, 106, "[A]Select [B]Resume", COL_MUTED, 22);
        }
        present();
    }
}

/* ---------------------------------------------------------- draft loop */

static void run_deckbuilder(void);

/* Returns 0 when the draft finished, 1 when the player abandoned it. */
static int run_draft_loop(void) {
    int show_rules = 0;
    int scroll = 0;

    for (int pack = 0; pack < NUM_PACKS; pack++) {
        int dir = (pack % 2 == 0) ? 1 : -1;
        int psize = g_hdr->pack_size;
        if (psize > MAX_PACK_SIZE) psize = MAX_PACK_SIZE;

        for (int pick = 0; pick < psize; pick++) {
            int human_holder = (0 - (pick * dir) + NUM_SEATS * 8) % NUM_SEATS;
            int cursor = 0;
            int dirty = 1;

            while (1) {
                poll_keys();
                int cnt = g_pack_counts[pack][human_holder];
                if (cnt == 0) break;

                if (key_hit(KEY_START)) {
                    int choice = run_pause_menu();
                    if (choice == 1) run_pool_view();
                    else if (choice == 2) return 1;
                    dirty = 1;
                }

                if (key_hit(KEY_UP) && cursor > 0) { cursor--; scroll = 0; dirty = 1; sfx_move(); }
                if (key_hit(KEY_DOWN) && cursor < cnt - 1) { cursor++; scroll = 0; dirty = 1; sfx_move(); }
                if (key_hit(KEY_SELECT)) { show_rules = !show_rules; scroll = 0; dirty = 1; sfx_move(); }
                if (show_rules) {
                    if (key_hit(KEY_R)) {
                        scroll += 5;
                        scroll = clamp_scroll(g_packs[pack][human_holder][cursor], scroll);
                        dirty = 1;
                        sfx_move();
                    }
                    if (key_hit(KEY_L)) {
                        scroll -= 5;
                        scroll = clamp_scroll(g_packs[pack][human_holder][cursor], scroll);
                        dirty = 1;
                        sfx_move();
                    }
                }
                if (key_hit(KEY_A)) {
                    uint16_t picked = g_packs[pack][human_holder][cursor];
                    g_seat_pools[0][g_seat_pool_counts[0]++] = picked;
                    for (int i = cursor; i < cnt - 1; i++) {
                        g_packs[pack][human_holder][i] = g_packs[pack][human_holder][i + 1];
                    }
                    g_pack_counts[pack][human_holder]--;
                    sfx_pick();
                    break;
                }

                if (dirty) {
                    dirty = 0;
                    fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

                    char hdr[64];
                    snprintf(hdr, sizeof(hdr), "P%d Pick %d/%d  Pool:%d [ST]Menu",
                             pack + 1, pick + 1, psize, g_seat_pool_counts[0]);
                    draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
                    draw_text(6, 5, hdr, COL_ACCENT, 38);

                    draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
                    for (int i = 0; i < cnt; i++) {
                        uint16_t cid = g_packs[pack][human_holder][i];
                        int ry = 20 + i * 9;
                        if (i == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
                        fill_rect(5, ry + 1, 4, 5, card_color(g_cards[cid].colors));
                        draw_text_el(11, ry, g_cards[cid].name,
                                     i == cursor ? COL_ACCENT : COL_TEXT, 19);
                    }

                    draw_card_panel(g_packs[pack][human_holder][cursor], show_rules, scroll,
                                    "[SEL]Text [A]Pick");
                }
                present();
            }

            for (int s = 1; s < NUM_SEATS; s++) {
                int holder = (s - (pick * dir) + NUM_SEATS * 8) % NUM_SEATS;
                bot_pick_card(pack, s, holder);
            }
        }
    }
    run_deckbuilder();
    return 0;
}

/* -------------------------------------------------------- deckbuilding */

static void save_current_deck(int slot) {
    SavedDraft sd;
    sd.magic = SAVE_MAGIC;
    sd.seed = g_current_seed;
    sd.pool_count = g_seat_pool_counts[0];
    for (int i = 0; i < MAX_POOL_SIZE; i++) {
        sd.pool_ids[i] = g_seat_pools[0][i];
        sd.maindeck[i] = g_maindeck[i];
    }
    for (int i = 0; i < 5; i++) sd.basics[i] = g_basics[i];
    sram_write(slot * sizeof(SavedDraft), &sd, sizeof(SavedDraft));
}

static void run_deckbuilder(void) {
    int cursor = 0;
    int view_mode = 0; /* 0 = pool list, 1 = breakdown, 2 = basics */
    int show_rules = 0;
    int scroll = 0;
    int dirty = 1;
    const char* land_names[5] = { "Plains", "Island", "Swamp", "Mountain", "Forest" };
    const char* view_names[3] = { "LIST", "CURVE", "LANDS" };

    while (1) {
        poll_keys();

        if (key_hit(KEY_B)) { sfx_move(); return; }
        /*
         * SELECT opens the card text on the decklist and steps through the deck
         * screens everywhere else: decklist -> curve -> basic lands -> decklist.
         */
        if (key_hit(KEY_SELECT)) {
            if (view_mode == 0) show_rules = !show_rules;
            else if (view_mode == 1) view_mode = 2;
            else view_mode = 0;
            cursor = 0;
            scroll = 0;
            dirty = 1;
            sfx_move();
        }
        if (key_hit(KEY_START)) {
            save_current_deck(0);
            sfx_ok();
            draw_box(50, 68, 140, 24, COL_PANEL, COL_GREEN);
            draw_text(64, 76, "SAVED TO SLOT 1!", COL_GREEN, 20);
            present();
            wait_frames(45);
            dirty = 1;
        }

        if (view_mode == 0) {
            int cnt = g_seat_pool_counts[0];
            if (key_hit(KEY_UP) && cursor > 0) { cursor--; scroll = 0; dirty = 1; sfx_move(); }
            if (key_hit(KEY_DOWN) && cursor < cnt - 1) { cursor++; scroll = 0; dirty = 1; sfx_move(); }
            if (show_rules && cnt > 0) {
                if (key_hit(KEY_R)) { scroll += 5; scroll = clamp_scroll(g_seat_pools[0][cursor], scroll); dirty = 1; sfx_move(); }
                if (key_hit(KEY_L)) { scroll -= 5; scroll = clamp_scroll(g_seat_pools[0][cursor], scroll); dirty = 1; sfx_move(); }
            } else {
                /* L/R step to the other deck screens while the text view is closed. */
                if (key_hit(KEY_R)) { view_mode = 1; cursor = 0; scroll = 0; dirty = 1; sfx_move(); }
                if (key_hit(KEY_L)) { view_mode = 2; cursor = 0; scroll = 0; dirty = 1; sfx_move(); }
                if (key_hit(KEY_A) && cnt > 0) {
                    g_maindeck[cursor] = !g_maindeck[cursor];
                    dirty = 1;
                    sfx_move();
                }
            }
        } else if (view_mode == 1) {
            if (key_hit(KEY_R)) { view_mode = 2; cursor = 0; dirty = 1; sfx_move(); }
            if (key_hit(KEY_L)) { view_mode = 0; cursor = 0; dirty = 1; sfx_move(); }
        } else if (view_mode == 2) {
            if (key_hit(KEY_UP) && cursor > 0) { cursor--; dirty = 1; sfx_move(); }
            if (key_hit(KEY_DOWN) && cursor < 4) { cursor++; dirty = 1; sfx_move(); }
            if (key_hit(KEY_LEFT) && g_basics[cursor] > 0) { g_basics[cursor]--; dirty = 1; }
            if (key_hit(KEY_RIGHT) && g_basics[cursor] < 40) { g_basics[cursor]++; dirty = 1; }
            if (key_hit(KEY_L) && g_basics[cursor] > 0) {
                g_basics[cursor] = (g_basics[cursor] > 5) ? g_basics[cursor] - 5 : 0;
                dirty = 1;
            }
            if (key_hit(KEY_R) && g_basics[cursor] < 40) {
                g_basics[cursor] = (g_basics[cursor] < 35) ? g_basics[cursor] + 5 : 40;
                dirty = 1;
            }
        }

        if (dirty) {
            dirty = 0;
            int main_cnt = 0, crea_cnt = 0, land_cnt = 0;
            int curve[8] = {0};
            for (int i = 0; i < 5; i++) land_cnt += g_basics[i];
            for (int i = 0; i < g_seat_pool_counts[0]; i++) {
                if (g_maindeck[i]) {
                    main_cnt++;
                    const CubeCard* c = &g_cards[g_seat_pools[0][i]];
                    if (c->is_creature) crea_cnt++;
                    int cmc = c->cmc > 7 ? 7 : c->cmc;
                    curve[cmc]++;
                }
            }
            int total_deck = main_cnt + land_cnt;

            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

            char hdr[64];
            snprintf(hdr, sizeof(hdr), "DECK:%d (%d+%dL) %s [ST]Save",
                     total_deck, main_cnt, land_cnt, view_names[view_mode]);
            draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
            draw_text(6, 5, hdr, total_deck >= 40 ? COL_GREEN : COL_ACCENT, 38);

            if (view_mode == 0) {
                int cnt = g_seat_pool_counts[0];
                draw_pool_list(cursor, 1);
                draw_text(5, 150, "[L/R]View [SEL]Text", COL_MUTED, 21);
                if (cnt > 0)
                    draw_card_panel(g_seat_pools[0][cursor], show_rules, scroll,
                                    "[SEL]Text [A]Deck");
            } else if (view_mode == 1) {
                draw_box(2, 17, SCREEN_W - 4, 141, COL_PANEL, COL_BORDER);
                draw_text(10, 23, "MANA CURVE BREAKDOWN", COL_ACCENT, 30);
                for (int c = 0; c < 8; c++) {
                    int bx = 18 + c * 26;
                    int h = curve[c] * 7;
                    if (h > 70) h = 70;
                    if (h > 0) fill_rect(bx, 105 - h, 16, h, COL_HILITE);
                    char lbl[4];
                    snprintf(lbl, sizeof(lbl), c == 7 ? "7+" : "%d", c);
                    draw_text(bx + 4, 109, lbl, COL_TEXT, 3);
                    snprintf(lbl, sizeof(lbl), "%d", curve[c]);
                    draw_text(bx + 4, 96 - h, lbl, COL_ACCENT, 3);
                }
                char stats[40];
                snprintf(stats, sizeof(stats), "Creatures:%d Spells:%d Lands:%d",
                         crea_cnt, main_cnt - crea_cnt, land_cnt);
                draw_text(10, 128, stats, COL_TEXT, 36);
                draw_text(10, 144, "[SEL]Basics [START]Save [B]Exit", COL_MUTED, 36);
            } else {
                draw_box(2, 17, SCREEN_W - 4, 141, COL_PANEL, COL_BORDER);
                draw_text(10, 24, "ADD BASIC LANDS (L/R to adjust)", COL_ACCENT, 36);
                for (int i = 0; i < 5; i++) {
                    int ry = 44 + i * 16;
                    if (i == cursor) fill_rect(8, ry - 2, 220, 12, COL_HILITE);
                    char line[32];
                    snprintf(line, sizeof(line), "%-10s : %2d", land_names[i], g_basics[i]);
                    draw_text(14, ry, line, i == cursor ? COL_ACCENT : COL_TEXT, 24);
                }
                draw_text(10, 144, "[SEL]Decklist [START]Save [B]Exit", COL_MUTED, 36);
            }
        }
        present();
    }
}

/* -------------------------------------------------------- cube browser */

static void run_cube_browser(void) {
    int cursor = 0;
    int show_rules = 0;
    int scroll = 0;
    int dirty = 1;

    while (1) {
        poll_keys();

        if (key_hit(KEY_B)) { sfx_move(); return; }
        if (key_hit(KEY_UP) && cursor > 0) { cursor--; scroll = 0; dirty = 1; sfx_move(); }
        if (key_hit(KEY_DOWN) && cursor < (int)g_hdr->card_count - 1) { cursor++; scroll = 0; dirty = 1; sfx_move(); }
        if (key_hit(KEY_L) && !show_rules) { cursor -= 10; if (cursor < 0) cursor = 0; scroll = 0; dirty = 1; sfx_move(); }
        if (key_hit(KEY_R) && !show_rules) {
            cursor += 10;
            if (cursor >= (int)g_hdr->card_count) cursor = g_hdr->card_count - 1;
            scroll = 0;
            dirty = 1;
            sfx_move();
        }
        if (key_hit(KEY_SELECT)) { show_rules = !show_rules; scroll = 0; dirty = 1; sfx_move(); }
        if (show_rules) {
            if (key_hit(KEY_R)) { scroll += 5; scroll = clamp_scroll((uint16_t)cursor, scroll); dirty = 1; sfx_move(); }
            if (key_hit(KEY_L)) { scroll -= 5; scroll = clamp_scroll((uint16_t)cursor, scroll); dirty = 1; sfx_move(); }
        }

        if (dirty) {
            dirty = 0;
            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

            char hdr[64];
            snprintf(hdr, sizeof(hdr), "CUBE BROWSER (%d/%lu) [B]Back",
                     cursor + 1, (unsigned long)g_hdr->card_count);
            draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
            draw_text(6, 5, hdr, COL_ACCENT, 38);

            int list_scroll = (cursor > 13) ? cursor - 13 : 0;
            draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
            for (int i = 0; i < 14 && (list_scroll + i) < (int)g_hdr->card_count; i++) {
                int idx = list_scroll + i;
                int ry = 20 + i * 9;
                if (idx == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
                fill_rect(5, ry + 1, 4, 5, card_color(g_cards[idx].colors));
                draw_text_el(11, ry, g_cards[idx].name,
                             idx == cursor ? COL_ACCENT : COL_TEXT, 19);
            }

            draw_card_panel((uint16_t)cursor, show_rules, scroll, "[SEL]Text [B]Back");
        }
        present();
    }
}

/* ---------------------------------------------------------------- main */

int main(void) {
    REG_DISPCNT = MODE_3 | BG2_ENABLE;
    audio_init();
    init_cube_pointers();

    if (!g_data_valid) {
        fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);
        draw_box(10, 30, 220, 100, COL_PANEL, COL_ACCENT);
        draw_text(22, 46, "GBA MTG CUBE ENGINE v1.4", COL_ACCENT, 32);
        draw_text(22, 64, "Template ROM booted OK!", COL_GREEN, 32);
        draw_text(22, 82, "Waiting for MTGCUBE_DATA_V1", COL_TEXT, 32);
        draw_text(22, 94, "payload at 0x08020000.", COL_TEXT, 32);
        draw_text(22, 112, "Patch with Base44 Cube Builder.", COL_MUTED, 32);
        while (1) present();
    }

    int menu = 0;
    int dirty = 1;
    uint32_t frame_seed = 0x9E3779B9;
    const char* items[4] = {
        "New Cube Draft (Random Seed)",
        "Load Saved Decklist (Slot 1)",
        "Replay Last Saved Draft Seed",
        "Browse Cube Cards"
    };

    while (1) {
        poll_keys();
        frame_seed += 17;

        if (key_hit(KEY_UP) && menu > 0) { menu--; dirty = 1; sfx_move(); }
        if (key_hit(KEY_DOWN) && menu < 3) { menu++; dirty = 1; sfx_move(); }
        if (key_hit(KEY_A) || key_hit(KEY_START)) {
            sfx_ok();
            if (menu == 0) {
                start_new_draft(frame_seed);
                run_draft_loop();
            } else if (menu == 1 || menu == 2) {
                SavedDraft sd;
                sram_read(0, &sd, sizeof(SavedDraft));
                if (sd.magic == SAVE_MAGIC && sd.pool_count > 0) {
                    if (menu == 1) {
                        g_current_seed = sd.seed;
                        g_seat_pool_counts[0] = sd.pool_count;
                        for (int i = 0; i < MAX_POOL_SIZE; i++) {
                            g_seat_pools[0][i] = sd.pool_ids[i];
                            g_maindeck[i] = sd.maindeck[i];
                        }
                        for (int i = 0; i < 5; i++) g_basics[i] = sd.basics[i];
                        run_deckbuilder();
                    } else {
                        start_new_draft(sd.seed);
                        run_draft_loop();
                    }
                }
            } else if (menu == 3) {
                run_cube_browser();
            }
            dirty = 1;
        }

        if (dirty) {
            dirty = 0;
            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

            draw_box(12, 10, 216, 44, COL_PANEL, COL_BORDER);
            draw_diamond(119, 15, COL_ACCENT);
            draw_text(60, 22, "GBA MTG CUBE DRAFTER", COL_ACCENT, 20);
            char sub[34];
            snprintf(sub, sizeof(sub), "Cube Loaded: %lu Cards", (unsigned long)g_hdr->card_count);
            draw_text(51, 33, sub, COL_GREEN, 23);
            draw_rule(28, 44, 184);

            draw_box(12, 58, 216, 86, COL_PANEL, COL_BORDER);
            for (int i = 0; i < 4; i++) {
                int ry = 68 + i * 16;
                if (i == menu) fill_rect(16, ry - 2, 208, 12, COL_HILITE);
                draw_text(22, ry, items[i], i == menu ? COL_ACCENT : COL_TEXT, 32);
            }
            draw_text(14, 148, "[UP/DN]Move [A]Select", COL_MUTED, 32);
        }
        present();
    }
    return 0;
}