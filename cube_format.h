#ifndef CUBE_FORMAT_H
#define CUBE_FORMAT_H

#include <stdint.h>

#define CUBE_MAGIC "MTGCUBE_DATA_V1"
#define CUBE_DATA_ROM_ADDR 0x08020000
#define ART_W 96
#define ART_H 72
#define ART_BYTES (ART_W * ART_H * 2)
#define MAX_CUBE_CARDS 720
#define MAX_PACK_SIZE 15
#define MAX_POOL_SIZE 45
#define NUM_SEATS 8
#define NUM_PACKS 3

// 32-byte header at 0x08020000
typedef struct __attribute__((packed)) {
    char     magic[16];        // "MTGCUBE_DATA_V1\0"
    uint32_t card_count;       // Number of cards in cube (<= 720)
    uint32_t pack_size;        // Cards per pack (default 15)
    uint32_t packs_per_player; // Packs per draft (default 3)
    uint32_t flags;            // Reserved (0)
} CubeHeader;

// 256-byte card record
typedef struct __attribute__((packed)) {
    char     name[40];         // Null-terminated card name
    char     mana_cost[16];    // e.g. "{2}{U}{U}"
    char     type_line[40];    // e.g. "Creature - Wizard"
    char     rules[144];       // Compact oracle text
    char     pt[8];            // e.g. "2/2" or ""
    uint8_t  cmc;              // Mana value (0-15)
    uint8_t  colors;           // Bitmask: 1=W, 2=U, 4=B, 8=R, 16=G
    uint8_t  is_creature;      // 1 if creature, 0 otherwise
    uint8_t  base_rating;      // 0-255 inclusion rate from sample decks
    uint32_t art_offset;       // Byte offset from start of Art Pixel Block
} CubeCard;

#endif
