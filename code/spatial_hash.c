#include "spatial_hash.h"
#include "foundation/array.h"
#include "foundation/math.h"
#include "foundation/log.h"
#include "foundation/rect.h"

enum {
    CELL_MAP_EMPTY = 0xffffffffu,
    MIN_CELL_MAP_CAPACITY = 64,
    // Empty cells are only compacted when there are at least this many
    MIN_EMPTY_CELLS_TO_COMPACT = 256,
};

static uint32_t next_pow2(uint32_t v)
{
    uint32_t p = 1;
    while (p < v)
    {
        p <<= 1;
    }
    return p;
}

static inline uint32_t cell_hash(int32_t x, int32_t y)
{
    uint32_t h = (uint32_t)x * 0x9E3779B1u ^ (uint32_t)y * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 13;
    return h;
}

static void cell_map_insert(Spatial_Hash *hash, int32_t x, int32_t y, uint32_t cell_index)
{
    const uint32_t mask = hash->cell_map_capacity - 1;
    uint32_t slot = cell_hash(x, y) & mask;
    while (hash->cell_map[slot] != CELL_MAP_EMPTY)
    {
        slot = (slot + 1) & mask;
    }
    hash->cell_map[slot] = cell_index;
}

static void cell_map_rebuild(Spatial_Hash *hash, uint32_t capacity)
{
    Allocator *a = hash->allocator;
    if (capacity != hash->cell_map_capacity)
    {
        c_free(a, hash->cell_map, sizeof(uint32_t) * hash->cell_map_capacity);
        hash->cell_map = c_alloc(a, sizeof(uint32_t) * capacity);
        hash->cell_map_capacity = capacity;
    }
    memset(hash->cell_map, 0xff, sizeof(uint32_t) * capacity);

    const uint32_t num_cells = (uint32_t)array_size(hash->cells);
    for (uint32_t i = 0; i < num_cells; ++i)
    {
        cell_map_insert(hash, hash->cells[i].x, hash->cells[i].y, i);
    }
}

static Spatial_Cell *find_cell(const Spatial_Hash *hash, int32_t x, int32_t y)
{
    const uint32_t mask = hash->cell_map_capacity - 1;
    uint32_t slot = cell_hash(x, y) & mask;
    for (;;)
    {
        const uint32_t cell_index = hash->cell_map[slot];
        if (cell_index == CELL_MAP_EMPTY)
        {
            return 0;
        }
        Spatial_Cell *cell = &hash->cells[cell_index];
        if (cell->x == x && cell->y == y)
        {
            return cell;
        }
        slot = (slot + 1) & mask;
    }
}

static Spatial_Cell *find_or_create_cell(Spatial_Hash *hash, int32_t x, int32_t y)
{
    Spatial_Cell *cell = find_cell(hash, x, y);
    if (cell)
    {
        return cell;
    }

    const uint32_t num_cells = (uint32_t)array_size(hash->cells);
    if ((num_cells + 1) * 2 > hash->cell_map_capacity)
    {
        array_push(hash->cells, ((Spatial_Cell) { .x = x, .y = y, .entries = 0 }), hash->allocator);
        cell_map_rebuild(hash, hash->cell_map_capacity * 2);
    }
    else
    {
        array_push(hash->cells, ((Spatial_Cell) { .x = x, .y = y, .entries = 0 }), hash->allocator);
        cell_map_insert(hash, x, y, num_cells);
    }
    
    return &hash->cells[num_cells];
}

static void maybe_compact_cells(Spatial_Hash *hash)
{
    const uint32_t num_cells = (uint32_t)array_size(hash->cells);
    if (hash->num_empty_cells < MIN_EMPTY_CELLS_TO_COMPACT || hash->num_empty_cells * 2 < num_cells)
    {
        return;
    }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < num_cells; ++i)
    {
        Spatial_Cell *cell = &hash->cells[i];
        if (array_size(cell->entries) == 0)
        {
            array_free(cell->entries, hash->allocator);
        }
        else
        {
            hash->cells[kept++] = *cell;
        }
    }
    array_reset_to(hash->cells, kept);
    hash->num_empty_cells = 0;

    uint32_t capacity = next_pow2(kept * 2 + 2);
    if (capacity < hash->min_cell_map_capacity)
    {
        capacity = hash->min_cell_map_capacity;
    }
    cell_map_rebuild(hash, capacity);
}

Spatial_Hash *spatial_hash_create(float cell_size, int initial_cells, struct Allocator *a)
{
    Spatial_Hash *hash = c_alloc(a, sizeof(*hash));
    memset(hash, 0, sizeof(*hash));

    hash->inv_cell_size = 1.f / cell_size;
    hash->allocator = a;

    uint32_t capacity = next_pow2(initial_cells > 0 ? (uint32_t)initial_cells * 2 : 0);
    if (capacity < MIN_CELL_MAP_CAPACITY)
    {
        capacity = MIN_CELL_MAP_CAPACITY;
    }
    hash->min_cell_map_capacity = capacity;
    hash->cell_map_capacity = capacity;
    hash->cell_map = c_alloc(a, sizeof(uint32_t) * capacity);
    memset(hash->cell_map, 0xff, sizeof(uint32_t) * capacity);

    return hash;
}

void spatial_hash_destroy(Spatial_Hash *hash)
{
    Allocator *a = hash->allocator;
    for (Spatial_Cell *cell = hash->cells; cell != array_end(hash->cells); ++cell)
    {
        array_free(cell->entries, a);
    }
    array_free(hash->cells, a);
    c_free(a, hash->cell_map, sizeof(uint32_t) * hash->cell_map_capacity);

    array_free(hash->rects, a);
    array_free(hash->free_slots, a);
    array_free(hash->generation, a);

    c_free(a, hash, sizeof(*hash));
}

typedef struct Cell_Range {
    int32_t x0, y0, x1, y1;
} Cell_Range;

static Cell_Range make_cell_range(const Spatial_Hash *hash, Rect rect)
{
    const float inv_cell_size = hash->inv_cell_size;
    return (Cell_Range) {
        .x0 = (int32_t)floorf(rect.x * inv_cell_size),
        .y0 = (int32_t)floorf(rect.y * inv_cell_size),
        .x1 = (int32_t)floorf((rect.x + rect.w) * inv_cell_size),
        .y1 = (int32_t)floorf((rect.y + rect.h) * inv_cell_size),
    };
}

static void insert_entries(Spatial_Hash *hash, uint32_t index, Rect rect)
{
    const Cell_Range r = make_cell_range(hash, rect);
    for (int32_t x = r.x0; x <= r.x1; ++x)
    {
        for (int32_t y = r.y0; y <= r.y1; ++y)
        {
            uint32_t index_flags = index;
            if (x == r.x0)
            {
                index_flags |= SPATIAL_ENTRY_FIRST_COLUMN;
            }
            if (y == r.y0)
            {
                index_flags |= SPATIAL_ENTRY_FIRST_ROW;
            }

            const Spatial_Cell_Entry entry = {
                .rect = rect,
                .index_flags = index_flags,
            };
            Spatial_Cell *cell = find_or_create_cell(hash, x, y);
            if (array_size(cell->entries) == 0 && array_capacity(cell->entries) > 0)
            {
                // Reusing a previously emptied cell
                --hash->num_empty_cells;
            }
            array_push(cell->entries, entry, hash->allocator);
        }
    }
}

static inline Spatial_Cell_Entry *find_entry(Spatial_Cell *cell, uint32_t index)
{
    Spatial_Cell_Entry *entries = cell->entries;
    for (uint64_t i = 0; i < array_size(entries); ++i)
    {
        if ((entries[i].index_flags & SPATIAL_ENTRY_INDEX_MASK) == index)
        {
            return &entries[i];
        }
    }
    return 0;
}

static void remove_entries(Spatial_Hash *hash, uint32_t index, Rect rect)
{
    const Cell_Range r = make_cell_range(hash, rect);
    for (int32_t x = r.x0; x <= r.x1; ++x)
    {
        for (int32_t y = r.y0; y <= r.y1; ++y)
        {
            Spatial_Cell *cell = find_cell(hash, x, y);
            Spatial_Cell_Entry *entry = cell ? find_entry(cell, index) : 0;
            if (entry)
            {
                // Order within a cell does not matter; swap with last
                *entry = array_pop(cell->entries);
                if (array_size(cell->entries) == 0)
                {
                    ++hash->num_empty_cells;
                }
            }
        }
    }
}

EntityId spatial_hash_add(Spatial_Hash *hash, Rect rect)
{
    uint32_t index;
    check(hash->num_slots < SPATIAL_ENTRY_INDEX_MASK);
    if (array_size(hash->free_slots) != 0)
    {
        index = array_pop(hash->free_slots);
        hash->rects[index] = rect;
    }
    else
    {
        index = hash->num_slots++;
        array_push(hash->generation, 0, hash->allocator);
        array_push(hash->rects, rect, hash->allocator);
    }

    insert_entries(hash, index, rect);

    return (EntityId) {
        .index = index,
        .generation = hash->generation[index],
    };
}

bool spatial_hash_remove(Spatial_Hash *hash, EntityId e)
{
    if (!is_entity_alive(hash, e))
    {
        return false;
    }

    remove_entries(hash, e.index, hash->rects[e.index]);

    ++hash->generation[e.index];
    array_push(hash->free_slots, e.index, hash->allocator);

    maybe_compact_cells(hash);
    return true;
}

bool spatial_hash_move(Spatial_Hash *hash, EntityId e, Rect rect)
{
    if (!is_entity_alive(hash, e))
    {
        return false;
    }

    const Rect old_rect = hash->rects[e.index];
    hash->rects[e.index] = rect;

    const Cell_Range old_range = make_cell_range(hash, old_rect);
    const Cell_Range new_range = make_cell_range(hash, rect);
    if (memcmp(&old_range, &new_range, sizeof(Cell_Range)) == 0)
    {
        // Still in the same cells: only the rect copies change
        for (int32_t x = new_range.x0; x <= new_range.x1; ++x)
        {
            for (int32_t y = new_range.y0; y <= new_range.y1; ++y)
            {
                Spatial_Cell *cell = find_cell(hash, x, y);
                Spatial_Cell_Entry *entry = cell ? find_entry(cell, e.index) : 0;
                if (entry)
                {
                    entry->rect = rect;
                }
            }
        }
        return true;
    }

    remove_entries(hash, e.index, old_rect);
    insert_entries(hash, e.index, rect);
    maybe_compact_cells(hash);

    return true;
}

static inline void query_cell(const Spatial_Hash *hash, const Spatial_Cell *cell, Rect rect, Cell_Range r, EntityId **result, Allocator *a)
{
    uint32_t required_flags = 0;
    if (cell->x != r.x0)
    {
        required_flags |= SPATIAL_ENTRY_FIRST_COLUMN;
    }
    if (cell->y != r.y0)
    {
        required_flags |= SPATIAL_ENTRY_FIRST_ROW;
    }

    const Spatial_Cell_Entry *entries = cell->entries;
    const uint64_t count = array_size(entries);
    for (uint64_t i = 0; i < count; ++i)
    {
        const Spatial_Cell_Entry *entry = &entries[i];
        if ((entry->index_flags & required_flags) == required_flags && rect_intersect(rect, entry->rect))
        {
            const uint32_t index = entry->index_flags & SPATIAL_ENTRY_INDEX_MASK;
            const EntityId id = { .index = index, .generation = hash->generation[index] };
            array_push(*result, id, a);
        }
    }
}

void spatial_hash_query_entities(Spatial_Hash *hash, Rect rect, EntityId **result, struct Allocator *a)
{
    array_reset(*result);

    const Cell_Range r = make_cell_range(hash, rect);
    const int64_t range_cells = ((int64_t)r.x1 - r.x0 + 1) * ((int64_t)r.y1 - r.y0 + 1);
    if (range_cells <= 0)
    {
        return;
    }

    const uint64_t num_cells = array_size(hash->cells);
    if ((uint64_t)range_cells > num_cells)
    {
        // Query spans more cells than exist: walk the occupied cells instead
        for (const Spatial_Cell *cell = hash->cells; cell != array_end(hash->cells); ++cell)
        {
            if (cell->x >= r.x0 && cell->x <= r.x1 && cell->y >= r.y0 && cell->y <= r.y1)
            {
                query_cell(hash, cell, rect, r, result, a);
            }
        }
        return;
    }

    for (int32_t x = r.x0; x <= r.x1; ++x)
    {
        for (int32_t y = r.y0; y <= r.y1; ++y)
        {
            const Spatial_Cell *cell = find_cell(hash, x, y);
            if (cell)
            {
                query_cell(hash, cell, rect, r, result, a);
            }
        }
    }
}
