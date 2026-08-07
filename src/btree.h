#ifndef BTREE_H
#define BTREE_H

/* ============================================================
 * btree.h — B+ tree node layout and public API
 *
 * Storage engine: all rows live in leaf nodes of a B+ tree.
 * Leaf nodes form a linked list for sequential scans.
 * Internal nodes route key lookups to the correct leaf.
 * ============================================================ */

#include "pager.h"

/* ---- Common node header ---------------------------------- */
#define NODE_TYPE_SIZE          sizeof(uint8_t)
#define NODE_TYPE_OFFSET        0
#define IS_ROOT_SIZE            sizeof(uint8_t)
#define IS_ROOT_OFFSET          (NODE_TYPE_OFFSET + NODE_TYPE_SIZE)
#define PARENT_POINTER_SIZE     sizeof(uint32_t)
#define PARENT_POINTER_OFFSET   (IS_ROOT_OFFSET + IS_ROOT_SIZE)
#define COMMON_NODE_HEADER_SIZE (NODE_TYPE_SIZE + IS_ROOT_SIZE + PARENT_POINTER_SIZE)

/* ---- Leaf node header ------------------------------------ */
#define LEAF_NODE_NUM_CELLS_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NUM_CELLS_OFFSET COMMON_NODE_HEADER_SIZE
#define LEAF_NODE_NEXT_LEAF_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NEXT_LEAF_OFFSET (LEAF_NODE_NUM_CELLS_OFFSET + LEAF_NODE_NUM_CELLS_SIZE)
#define LEAF_NODE_HEADER_SIZE \
  (COMMON_NODE_HEADER_SIZE + LEAF_NODE_NUM_CELLS_SIZE + LEAF_NODE_NEXT_LEAF_SIZE)

/* ---- Leaf node body -------------------------------------- */
#define LEAF_NODE_KEY_SIZE          sizeof(uint32_t)
#define LEAF_NODE_KEY_OFFSET        0
#define LEAF_NODE_VALUE_SIZE        ROW_SIZE
#define LEAF_NODE_VALUE_OFFSET      (LEAF_NODE_KEY_OFFSET + LEAF_NODE_KEY_SIZE)
#define LEAF_NODE_CELL_SIZE         (LEAF_NODE_KEY_SIZE + LEAF_NODE_VALUE_SIZE)
#define LEAF_NODE_SPACE_FOR_CELLS   (PAGE_SIZE - LEAF_NODE_HEADER_SIZE)
#define LEAF_NODE_MAX_CELLS         (LEAF_NODE_SPACE_FOR_CELLS / LEAF_NODE_CELL_SIZE)
#define LEAF_NODE_RIGHT_SPLIT_COUNT ((LEAF_NODE_MAX_CELLS + 1) / 2)
#define LEAF_NODE_LEFT_SPLIT_COUNT  ((LEAF_NODE_MAX_CELLS + 1) - LEAF_NODE_RIGHT_SPLIT_COUNT)

/* ---- Internal node header -------------------------------- */
#define INTERNAL_NODE_NUM_KEYS_SIZE      sizeof(uint32_t)
#define INTERNAL_NODE_NUM_KEYS_OFFSET    COMMON_NODE_HEADER_SIZE
#define INTERNAL_NODE_RIGHT_CHILD_SIZE   sizeof(uint32_t)
#define INTERNAL_NODE_RIGHT_CHILD_OFFSET \
  (INTERNAL_NODE_NUM_KEYS_OFFSET + INTERNAL_NODE_NUM_KEYS_SIZE)
#define INTERNAL_NODE_HEADER_SIZE \
  (COMMON_NODE_HEADER_SIZE + INTERNAL_NODE_NUM_KEYS_SIZE + INTERNAL_NODE_RIGHT_CHILD_SIZE)

/* ---- Internal node body ---------------------------------- */
#define INTERNAL_NODE_KEY_SIZE   sizeof(uint32_t)
#define INTERNAL_NODE_CHILD_SIZE sizeof(uint32_t)
#define INTERNAL_NODE_CELL_SIZE  (INTERNAL_NODE_CHILD_SIZE + INTERNAL_NODE_KEY_SIZE)
#define INTERNAL_NODE_MAX_CELLS  3  /* kept small to exercise splits in tests */

typedef enum { NODE_INTERNAL, NODE_LEAF } NodeType;

/* ---- Node accessor functions ----------------------------- */
NodeType  get_node_type(void* node);
void      set_node_type(void* node, NodeType type);
bool      is_node_root(void* node);
void      set_node_root(void* node, bool is_root);
uint32_t* node_parent(void* node);

uint32_t* leaf_node_num_cells(void* node);
uint32_t* leaf_node_next_leaf(void* node);
void*     leaf_node_cell(void* node, uint32_t cell_num);
uint32_t* leaf_node_key(void* node, uint32_t cell_num);
void*     leaf_node_value(void* node, uint32_t cell_num);
void      initialize_leaf_node(void* node);

uint32_t* internal_node_num_keys(void* node);
uint32_t* internal_node_right_child(void* node);
uint32_t* internal_node_cell(void* node, uint32_t cell_num);
uint32_t* internal_node_child(void* node, uint32_t child_num);
uint32_t* internal_node_key(void* node, uint32_t key_num);
void      initialize_internal_node(void* node);

/* ---- Tree operations ------------------------------------- */
uint32_t get_node_max_key(Pager* pager, void* node);
uint32_t get_unused_page_num(Pager* pager);

Cursor* table_find(Table* table, uint32_t key);
Cursor* table_start(Table* table);
void*   cursor_value(Cursor* cursor);
void    cursor_advance(Cursor* cursor);

void leaf_node_insert(Cursor* cursor, uint32_t key, Row* value);
void internal_node_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num);
void internal_node_split_and_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num);

/* ---- Row serialisation ----------------------------------- */
void serialize_row(Row* source, void* destination);
void deserialize_row(void* source, Row* destination);

/* ---- Debug / meta commands ------------------------------- */
void print_row(Row* row);
void print_tree(Pager* pager, uint32_t page_num, uint32_t indentation_level);
void print_constants(void);

#endif /* BTREE_H */
