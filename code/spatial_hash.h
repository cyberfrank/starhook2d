#pragma once
#include "foundation/basic.h"

struct Allocator;

typedef union EntityId {
    struct {
        uint32_t index;
        uint32_t generation;
    };
    uint64_t id;
} EntityId;

// One entity reference inside a cell (20 bytes). The rect is duplicated here
// so queries can test overlap without touching the global rect array.
// `index_flags` holds the entity index plus two flags telling whether this
// cell is in the first column/row the entity covers, which is used to report
// an entity exactly once from queries spanning several of its cells.
enum {
    SPATIAL_ENTRY_FIRST_COLUMN = 1u << 31,
    SPATIAL_ENTRY_FIRST_ROW = 1u << 30,
    SPATIAL_ENTRY_INDEX_MASK = (1u << 30) - 1,
};

typedef struct Spatial_Cell_Entry {
    Rect rect;
    uint32_t index_flags;
} Spatial_Cell_Entry;

typedef struct Spatial_Cell {
    int32_t x;
    int32_t y;
    Spatial_Cell_Entry *entries;
} Spatial_Cell;

typedef struct Spatial_Hash {
    float inv_cell_size;

    // Open-addressing map (linear probing) from cell coordinate to an index
    // into `cells`. Capacity is a power of two and kept at most half full.
    uint32_t *cell_map;
    uint32_t cell_map_capacity;
    uint32_t min_cell_map_capacity;
    Spatial_Cell *cells;
    // Cells with no entries; compacted away once they become the majority
    uint32_t num_empty_cells;

    // Per entity rects
    Rect *rects;
    uint32_t *generation;
    uint32_t *free_slots;
    uint32_t num_slots;

    struct Allocator *allocator;
} Spatial_Hash;

Spatial_Hash *spatial_hash_create(float cell_size, int initial_cells, struct Allocator *a);

void spatial_hash_destroy(Spatial_Hash *hash);

EntityId spatial_hash_add(Spatial_Hash *hash, Rect rect);
bool spatial_hash_remove(Spatial_Hash *hash, EntityId e);
bool spatial_hash_move(Spatial_Hash *hash, EntityId e, Rect rect);

void spatial_hash_query_entities(Spatial_Hash *hash, Rect rect, EntityId **result, struct Allocator *a);

static inline bool is_entity_alive(Spatial_Hash *hash, EntityId e)
{
    return hash->generation[e.index] == e.generation;
}
