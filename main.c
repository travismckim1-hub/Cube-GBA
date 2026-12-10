#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "cube_format.h"
#include "font5x7.h"

// GBA Hardware Registers
#define REG_DISPCNT   (*(volatile uint32_t*)0x04000000)
#define REG_VCOUNT    (*(volatile uint16_t*)0x04000006)
#define REG_KEYINPUT  (*(volatile uint16_t*)0x04000130)
#define VRAM          ((volatile uint16_t*)0x06000000)
#define SRAM          ((volatile uint8_t*)0x0E000000)

#define MODE_3        0x0003
#define BG2_ENABLE    0x0400
#define SCREEN_W      240
#define SCREEN_H      160

// Key masks (active low in REG_KEYINPUT)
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

// UI Palette
#define COL_BG        RGB15(2, 3, 5)
#define COL_PANEL     RGB15(4, 5, 8)
#define COL_BORDER    RGB15(9, 11, 16)
#define COL_HILITE    RGB15(7, 13, 24)
#define COL_TEXT      RGB15(29, 29, 30)
#define COL_MUTED     RGB15(16, 17, 20)
#define COL_ACCENT    RGB15(30, 22, 6)
#define COL_GREEN     RGB15(8, 26, 12)
#define COL_RED       RGB15(28, 8, 8)

// MTG Colors
#define COL_W         RGB15(30, 29, 24)
#define COL_U         RGB15(6, 16, 30)
#define COL_B         RGB15(14, 10, 18)
#define COL_R         RGB15(28, 8, 6)
#define COL_G         RGB15(6, 22, 10)
#define COL_GOLD      RGB15(28, 22, 6)
#define COL_COLORLESS RGB15(18, 19, 21)

// SRAM Save Structure (16 slots)
#define SAVE_MAGIC    0x4D544731 // "MTG1"
#define MAX_SAVES     12

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seed;
    uint16_t pool_ids[MAX_POOL_SIZE];
    uint8_t  maindeck[MAX_POOL_SIZE]; // 1 = maindeck, 0 = sideboard
    uint8_t  basics[5];               // W, U, B, R, G
    uint8_t  pool_count;
    uint8_t  reserved[2];
} SavedDraft;

// Global Cube Pointers
static const CubeHeader* g_hdr = (const CubeHeader*)CUBE_DATA_ROM_ADDR;
static const CubeCard*   g_cards = (const CubeCard*)(CUBE_DATA_ROM_ADDR + sizeof(CubeHeader));
static const uint8_t*    g_synergy = 0;
static const uint16_t*   g_art_base = 0;
static int               g_data_valid = 0;

// Input state
static uint16_t g_keys_curr = 0, g_keys_prev = 0;
static inline void poll_keys(void) {
    g_keys_prev = g_keys_curr;
    g_keys_curr = (~REG_KEYINPUT) & 0x03FF;
}
static inline int key_hit(uint16_t mask) {
    return (g_keys_curr & mask) && !(g_keys_prev & mask);
}
static void wait_vblank(void) {
    while (REG_VCOUNT >= 160);
    while (REG_VCOUNT < 160);
}

// RNG (xorshift32)
static uint32_t g_rng_state = 0x12345678;
static uint32_t rng_next(void) {
    uint32_t x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng_state = x ? x : 0xCAFEBABE;
    return g_rng_state;
}

// Drawing primitives
static void fill_rect(int x, int y, int w, int h, uint16_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCREEN_W) w = SCREEN_W - x;
    if (y + h > SCREEN_H) h = SCREEN_H - y;
    for (int row = y; row < y + h; row++) {
        volatile uint16_t* dst = &VRAM[row * SCREEN_W + x];
        for (int colx = 0; colx < w; colx++) dst[colx] = col;
    }
}

static void draw_box(int x, int y, int w, int h, uint16_t fill, uint16_t border) {
    fill_rect(x, y, w, h, fill);
    fill_rect(x, y, w, 1, border);
    fill_rect(x, y + h - 1, w, 1, border);
    fill_rect(x, y, 1, h, border);
    fill_rect(x + w - 1, y, 1, h, border);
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
                VRAM[(y + cy) * SCREEN_W + (x + cx)] = col;
            }
        }
    }
}

static void draw_text(int x, int y, const char* s, uint16_t col, int max_chars) {
    for (int i = 0; s[i] && (max_chars <= 0 || i < max_chars); i++) {
        draw_char(x + i * 6, y, s[i], col);
    }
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
        volatile uint16_t* dst = &VRAM[(y + row) * SCREEN_W + x];
        const uint16_t* srow = &src[row * ART_W];
        for (int cx = 0; cx < ART_W; cx++) dst[cx] = srow[cx];
    }
}

// SRAM helpers (byte-by-byte access required by GBA SRAM bus)
static void sram_read(uint32_t offset, void* dst, uint32_t len) {
    uint8_t* d = (uint8_t*)dst;
    for (uint32_t i = 0; i < len; i++) d[i] = SRAM[offset + i];
}
static void sram_write(uint32_t offset, const void* src, uint32_t len) {
    const uint8_t* s = (const uint8_t*)src;
    for (uint32_t i = 0; i < len; i++) SRAM[offset + i] = s[i];
}

// Draft state
static uint16_t g_packs[NUM_PACKS][NUM_SEATS][MAX_PACK_SIZE];
static uint8_t  g_pack_counts[NUM_PACKS][NUM_SEATS];
static uint16_t g_seat_pools[NUM_SEATS][MAX_POOL_SIZE];
static uint8_t  g_seat_pool_counts[NUM_SEATS];
static uint32_t g_current_seed = 0x1337BEEF;

// Deckbuilder state
static uint8_t  g_maindeck[MAX_POOL_SIZE];
static uint8_t  g_basics[5]; // W, U, B, R, G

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

    // Tally bot's color affinities
    int color_counts[5] = {0,0,0,0,0};
    for (int p = 0; p < pool_cnt; p++) {
        uint8_t cm = g_cards[g_seat_pools[seat][p]].colors;
        for (int c = 0; c < 5; c++) if (cm & (1 << c)) color_counts[c]++;
    }

    for (int i = 0; i < cnt; i++) {
        uint16_t cid = g_packs[pack_idx][pack_holder][i];
        int32_t score = (int32_t)g_cards[cid].base_rating * 4;

        // Synergy with already-picked cards from sample decklists
        for (int p = 0; p < pool_cnt; p++) {
            uint16_t pid = g_seat_pools[seat][p];
            score += (int32_t)g_synergy[cid * ncards + pid];
        }
        // Color commitment bonus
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

// Forward declarations
static void run_deckbuilder(void);
static void run_cube_browser(void);

static void run_draft_loop(void) {
    int show_rules = 0;
    for (int pack = 0; pack < NUM_PACKS; pack++) {
        int dir = (pack % 2 == 0) ? 1 : -1; // Left, Right, Left
        int psize = g_hdr->pack_size;
        if (psize > MAX_PACK_SIZE) psize = MAX_PACK_SIZE;

        for (int pick = 0; pick < psize; pick++) {
            int human_holder = (0 - (pick * dir) + NUM_SEATS * 8) % NUM_SEATS;
            int cursor = 0;
            int dirty = 1;

            while (1) {
                wait_vblank();
                poll_keys();
                int cnt = g_pack_counts[pack][human_holder];
                if (cnt == 0) break;

                if (key_hit(KEY_UP) && cursor > 0) { cursor--; dirty = 1; }
                if (key_hit(KEY_DOWN) && cursor < cnt - 1) { cursor++; dirty = 1; }
                if (key_hit(KEY_SELECT)) { show_rules = !show_rules; dirty = 1; }
                if (key_hit(KEY_A)) {
                    uint16_t picked = g_packs[pack][human_holder][cursor];
                    g_seat_pools[0][g_seat_pool_counts[0]++] = picked;
                    for (int i = cursor; i < cnt - 1; i++) {
                        g_packs[pack][human_holder][i] = g_packs[pack][human_holder][i + 1];
                    }
                    g_pack_counts[pack][human_holder]--;
                    break;
                }

                if (dirty) {
                    dirty = 0;
                    fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

                    // Top bar
                    char hdr[42];
                    snprintf(hdr, sizeof(hdr), "P%d Pick %d/%d  Pool:%d",
                             pack + 1, pick + 1, psize, g_seat_pool_counts[0]);
                    draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
                    draw_text(6, 5, hdr, COL_ACCENT, 38);

                    // Left: Pack List
                    draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
                    for (int i = 0; i < cnt; i++) {
                        uint16_t cid = g_packs[pack][human_holder][i];
                        int ry = 20 + i * 9;
                        if (i == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
                        fill_rect(5, ry + 1, 4, 5, card_color(g_cards[cid].colors));
                        draw_text(11, ry, g_cards[cid].name,
                                  i == cursor ? COL_ACCENT : COL_TEXT, 19);
                    }

                    // Right: Card Preview
                    uint16_t cur_id = g_packs[pack][human_holder][cursor];
                    const CubeCard* c = &g_cards[cur_id];
                    draw_box(134, 17, 104, 141, COL_PANEL, COL_BORDER);
                    if (!show_rules) {
                        draw_card_art(138, 20, cur_id);
                        draw_text(138, 95, c->name, COL_ACCENT, 16);
                        draw_text(138, 105, c->mana_cost, COL_TEXT, 16);
                        draw_text(138, 115, c->type_line, COL_MUTED, 16);
                        if (c->pt[0]) draw_text(138, 126, c->pt, COL_GREEN, 8);
                        draw_text(138, 147, "[SEL]Text [A]Pick", COL_MUTED, 16);
                    } else {
                        draw_text(138, 21, c->name, COL_ACCENT, 16);
                        draw_text(138, 31, c->mana_cost, COL_TEXT, 16);
                        draw_wrapped(138, 42, 16, 11, c->rules, COL_TEXT);
                        draw_text(138, 147, "[SEL]Art  [A]Pick", COL_MUTED, 16);
                    }
                }
            }

            // Bots pick from their current packs
            for (int s = 1; s < NUM_SEATS; s++) {
                int holder = (s - (pick * dir) + NUM_SEATS * 8) % NUM_SEATS;
                bot_pick_card(pack, s, holder);
            }
        }
    }
    run_deckbuilder();
}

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
    int view_mode = 0; // 0 = list/art, 1 = breakdown, 2 = basics
    int dirty = 1;
    const char* land_names[5] = {"Plains", "Island", "Swamp", "Mountain", "Forest"};

    while (1) {
        wait_vblank();
        poll_keys();

        if (key_hit(KEY_B)) return;
        if (key_hit(KEY_SELECT)) { view_mode = (view_mode + 1) % 3; cursor = 0; dirty = 1; }
        if (key_hit(KEY_START)) {
            save_current_deck(0);
            draw_box(50, 68, 140, 24, COL_PANEL, COL_GREEN);
            draw_text(64, 76, "SAVED TO SLOT 1!", COL_GREEN, 20);
            for (int i = 0; i < 45; i++) wait_vblank();
            dirty = 1;
        }

        if (view_mode == 0) {
            int cnt = g_seat_pool_counts[0];
            if (key_hit(KEY_UP) && cursor > 0) { cursor--; dirty = 1; }
            if (key_hit(KEY_DOWN) && cursor < cnt - 1) { cursor++; dirty = 1; }
            if (key_hit(KEY_A) && cnt > 0) {
                g_maindeck[cursor] = !g_maindeck[cursor];
                dirty = 1;
            }
        } else if (view_mode == 2) {
            if (key_hit(KEY_UP) && cursor > 0) { cursor--; dirty = 1; }
            if (key_hit(KEY_DOWN) && cursor < 4) { cursor++; dirty = 1; }
            if (key_hit(KEY_RIGHT) && g_basics[cursor] < 30) { g_basics[cursor]++; dirty = 1; }
            if (key_hit(KEY_LEFT) && g_basics[cursor] > 0) { g_basics[cursor]--; dirty = 1; }
        }

        if (dirty) {
            dirty = 0;
            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);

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
            char hdr[42];
            snprintf(hdr, sizeof(hdr), "DECK:%d (%d+%dL) [SEL]View [ST]Save",
                     total_deck, main_cnt, land_cnt);
            draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
            draw_text(6, 5, hdr, total_deck >= 40 ? COL_GREEN : COL_ACCENT, 38);

            if (view_mode == 0) {
                int cnt = g_seat_pool_counts[0];
                int scroll = (cursor > 13) ? cursor - 13 : 0;
                draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
                for (int i = 0; i < 14 && (scroll + i) < cnt; i++) {
                    int idx = scroll + i;
                    uint16_t cid = g_seat_pools[0][idx];
                    int ry = 20 + i * 9;
                    if (idx == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
                    draw_text(5, ry, g_maindeck[idx] ? "*" : " ", COL_GREEN, 1);
                    fill_rect(12, ry + 1, 4, 5, card_color(g_cards[cid].colors));
                    draw_text(18, ry, g_cards[cid].name,
                              g_maindeck[idx] ? COL_TEXT : COL_MUTED, 18);
                }
                if (cnt > 0) {
                    uint16_t cur_id = g_seat_pools[0][cursor];
                    draw_box(134, 17, 104, 141, COL_PANEL, COL_BORDER);
                    draw_card_art(138, 20, cur_id);
                    draw_text(138, 96, g_cards[cur_id].name, COL_ACCENT, 16);
                    draw_text(138, 106, g_cards[cur_id].mana_cost, COL_TEXT, 16);
                    draw_text(138, 116, g_cards[cur_id].type_line, COL_MUTED, 16);
                    draw_text(138, 146, "[A]Main/SB [B]Exit", COL_MUTED, 16);
                }
            } else if (view_mode == 1) {
                // Breakdown screen (Mana Curve + Stats)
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
                snprintf(stats, sizeof(stats), "Creatures:%d  Spells:%d  Lands:%d",
                         crea_cnt, main_cnt - crea_cnt, land_cnt);
                draw_text(10, 128, stats, COL_TEXT, 36);
                draw_text(10, 144, "[SEL]Basics  [START]Save  [B]Exit", COL_MUTED, 36);
            } else {
                // Basic Lands screen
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
    }
}

static void run_cube_browser(void) {
    int cursor = 0, dirty = 1;
    while (1) {
        wait_vblank();
        poll_keys();
        if (key_hit(KEY_B)) return;
        if (key_hit(KEY_UP) && cursor > 0) { cursor--; dirty = 1; }
        if (key_hit(KEY_DOWN) && cursor < (int)g_hdr->card_count - 1) { cursor++; dirty = 1; }
        if (key_hit(KEY_L)) { cursor -= 10; if (cursor < 0) cursor = 0; dirty = 1; }
        if (key_hit(KEY_R)) { cursor += 10; if (cursor >= (int)g_hdr->card_count) cursor = g_hdr->card_count - 1; dirty = 1; }
        if (dirty) {
            dirty = 0;
            fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);
            char hdr[36];
            snprintf(hdr, sizeof(hdr), "CUBE BROWSER (%d/%lu) [B]Back", cursor + 1, g_hdr->card_count);
            draw_box(2, 2, SCREEN_W - 4, 13, COL_PANEL, COL_BORDER);
            draw_text(6, 5, hdr, COL_ACCENT, 36);
            draw_box(2, 17, 130, 141, COL_PANEL, COL_BORDER);
            int scroll = (cursor > 13) ? cursor - 13 : 0;
            for (int i = 0; i < 14 && (scroll + i) < (int)g_hdr->card_count; i++) {
                int idx = scroll + i;
                int ry = 20 + i * 9;
                if (idx == cursor) fill_rect(4, ry - 1, 126, 9, COL_HILITE);
                fill_rect(5, ry + 1, 4, 5, card_color(g_cards[idx].colors));
                draw_text(11, ry, g_cards[idx].name, idx == cursor ? COL_ACCENT : COL_TEXT, 19);
            }
            draw_box(134, 17, 104, 141, COL_PANEL, COL_BORDER);
            draw_card_art(138, 20, (uint16_t)cursor);
            draw_text(138, 96, g_cards[cursor].name, COL_ACCENT, 16);
            draw_text(138, 106, g_cards[cursor].mana_cost, COL_TEXT, 16);
            draw_text(138, 116, g_cards[cursor].type_line, COL_MUTED, 16);
        }
    }
}

int main(void) {
    REG_DISPCNT = MODE_3 | BG2_ENABLE;
    init_cube_pointers();

    if (!g_data_valid) {
        fill_rect(0, 0, SCREEN_W, SCREEN_H, COL_BG);
        draw_box(10, 30, 220, 100, COL_PANEL, COL_ACCENT);
        draw_text(22, 46, "GBA MTG CUBE ENGINE v1.0", COL_ACCENT, 32);
        draw_text(22, 64, "Template ROM booted OK!", COL_GREEN, 32);
        draw_text(22, 82, "Waiting for MTGCUBE_DATA_V1", COL_TEXT, 32);
        draw_text(22, 94, "payload at 0x08020000.", COL_TEXT, 32);
        draw_text(22, 112, "Patch with Base44 Cube Builder.", COL_MUTED, 32);
        while (1) wait_vblank();
    }

    int menu = 0, dirty = 1;
    uint32_t frame_seed = 0x9E3779B9;
    const char* items[4] = {
        "New Cube Draft (Random Seed)",
        "Load Saved Decklist (Slot 1)",
        "Replay Last Saved Draft Seed",
        "Browse Cube Cards"
    };

    while (1) {
        wait_vblank();
        poll_keys();
        frame_seed += 17;

        if (key_hit(KEY_UP) && menu > 0) { menu--; dirty = 1; }
        if (key_hit(KEY_DOWN) && menu < 3) { menu++; dirty = 1; }
        if (key_hit(KEY_A) || key_hit(KEY_START)) {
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
            draw_box(12, 14, 216, 36, COL_PANEL, COL_ACCENT);
            draw_text(24, 22, "GBA MTG CUBE DRAFTER", COL_ACCENT, 30);
            char sub[34];
            snprintf(sub, sizeof(sub), "Cube Loaded: %lu Cards", g_hdr->card_count);
            draw_text(24, 34, sub, COL_GREEN, 30);

            draw_box(12, 58, 216, 86, COL_PANEL, COL_BORDER);
            for (int i = 0; i < 4; i++) {
                int ry = 68 + i * 16;
                if (i == menu) fill_rect(16, ry - 2, 208, 12, COL_HILITE);
                draw_text(22, ry, items[i], i == menu ? COL_ACCENT : COL_TEXT, 32);
            }
            draw_text(14, 148, "[UP/DN]Move [A]Select", COL_MUTED, 32);
        }
    }
    return 0;
}
