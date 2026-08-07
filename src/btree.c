#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "btree.h"

/* ============================================================
 * Node accessor implementations
 * ============================================================ */

NodeType get_node_type(void* node) {
  return (NodeType)*((uint8_t*)((char*)node + NODE_TYPE_OFFSET));
}
void set_node_type(void* node, NodeType type) {
  *((uint8_t*)((char*)node + NODE_TYPE_OFFSET)) = (uint8_t)type;
}
bool is_node_root(void* node) {
  return (bool)*((uint8_t*)((char*)node + IS_ROOT_OFFSET));
}
void set_node_root(void* node, bool is_root) {
  *((uint8_t*)((char*)node + IS_ROOT_OFFSET)) = (uint8_t)is_root;
}
uint32_t* node_parent(void* node) {
  return (uint32_t*)((char*)node + PARENT_POINTER_OFFSET);
}

uint32_t* leaf_node_num_cells(void* node) {
  return (uint32_t*)((char*)node + LEAF_NODE_NUM_CELLS_OFFSET);
}
uint32_t* leaf_node_next_leaf(void* node) {
  return (uint32_t*)((char*)node + LEAF_NODE_NEXT_LEAF_OFFSET);
}
void* leaf_node_cell(void* node, uint32_t cell_num) {
  return (char*)node + LEAF_NODE_HEADER_SIZE + cell_num * LEAF_NODE_CELL_SIZE;
}
uint32_t* leaf_node_key(void* node, uint32_t cell_num) {
  return (uint32_t*)leaf_node_cell(node, cell_num);
}
void* leaf_node_value(void* node, uint32_t cell_num) {
  return (char*)leaf_node_cell(node, cell_num) + LEAF_NODE_KEY_SIZE;
}
void initialize_leaf_node(void* node) {
  set_node_type(node, NODE_LEAF);
  set_node_root(node, false);
  *leaf_node_num_cells(node) = 0;
  *leaf_node_next_leaf(node) = 0;
}

uint32_t* internal_node_num_keys(void* node) {
  return (uint32_t*)((char*)node + INTERNAL_NODE_NUM_KEYS_OFFSET);
}
uint32_t* internal_node_right_child(void* node) {
  return (uint32_t*)((char*)node + INTERNAL_NODE_RIGHT_CHILD_OFFSET);
}
uint32_t* internal_node_cell(void* node, uint32_t cell_num) {
  return (uint32_t*)((char*)node + INTERNAL_NODE_HEADER_SIZE +
         cell_num * INTERNAL_NODE_CELL_SIZE);
}
uint32_t* internal_node_child(void* node, uint32_t child_num) {
  uint32_t num_keys = *internal_node_num_keys(node);
  if (child_num > num_keys) {
    printf("Tried to access child_num %d > num_keys %d\n", child_num, num_keys);
    exit(EXIT_FAILURE);
  }
  if (child_num == num_keys) {
    uint32_t* right = internal_node_right_child(node);
    if (*right == INVALID_PAGE_NUM) {
      printf("Tried to access right child of node, but was invalid page\n");
      exit(EXIT_FAILURE);
    }
    return right;
  }
  uint32_t* child = internal_node_cell(node, child_num);
  if (*child == INVALID_PAGE_NUM) {
    printf("Tried to access child %d of node, but was invalid page\n", child_num);
    exit(EXIT_FAILURE);
  }
  return child;
}
uint32_t* internal_node_key(void* node, uint32_t key_num) {
  return (uint32_t*)((char*)internal_node_cell(node, key_num) + INTERNAL_NODE_CHILD_SIZE);
}
void initialize_internal_node(void* node) {
  set_node_type(node, NODE_INTERNAL);
  set_node_root(node, false);
  *internal_node_num_keys(node) = 0;
  *internal_node_right_child(node) = INVALID_PAGE_NUM;
}

/* ============================================================
 * Row serialisation
 * ============================================================ */

void serialize_row(Row* source, void* destination) {
  char* dst = (char*)destination;
  memcpy(dst + ID_OFFSET,       &source->id,       ID_SIZE);
  memcpy(dst + USERNAME_OFFSET, &source->username, USERNAME_SIZE);
  memcpy(dst + EMAIL_OFFSET,    &source->email,    EMAIL_SIZE);
}

void deserialize_row(void* source, Row* destination) {
  char* src = (char*)source;
  memcpy(&destination->id,       src + ID_OFFSET,       ID_SIZE);
  memcpy(&destination->username, src + USERNAME_OFFSET, USERNAME_SIZE);
  memcpy(&destination->email,    src + EMAIL_OFFSET,    EMAIL_SIZE);
}

/* ============================================================
 * Tree helpers
 * ============================================================ */

uint32_t get_node_max_key(Pager* pager, void* node) {
  if (get_node_type(node) == NODE_LEAF)
    return *leaf_node_key(node, *leaf_node_num_cells(node) - 1);
  void* right_child = get_page(pager, *internal_node_right_child(node));
  return get_node_max_key(pager, right_child);
}

uint32_t get_unused_page_num(Pager* pager) { return pager->num_pages; }

/* ============================================================
 * Cursor operations
 * ============================================================ */

static Cursor* leaf_node_find(Table* table, uint32_t page_num, uint32_t key) {
  void* node = get_page(table->pager, page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);

  Cursor* cursor = malloc(sizeof(Cursor));
  cursor->table    = table;
  cursor->page_num = page_num;

  uint32_t min = 0, max = num_cells;
  while (min != max) {
    uint32_t mid = (min + max) / 2;
    uint32_t k   = *leaf_node_key(node, mid);
    if (key == k) { cursor->cell_num = mid; return cursor; }
    if (key < k) max = mid; else min = mid + 1;
  }
  cursor->cell_num = min;
  return cursor;
}

static Cursor* internal_node_find(Table* table, uint32_t page_num, uint32_t key) {
  void* node = get_page(table->pager, page_num);
  uint32_t num_keys    = *internal_node_num_keys(node);
  uint32_t min = 0, max = num_keys;
  while (min != max) {
    uint32_t mid = (min + max) / 2;
    if (*internal_node_key(node, mid) >= key) max = mid; else min = mid + 1;
  }
  uint32_t child_num = *internal_node_child(node, min);
  void* child = get_page(table->pager, child_num);
  return get_node_type(child) == NODE_LEAF
    ? leaf_node_find(table, child_num, key)
    : internal_node_find(table, child_num, key);
}

Cursor* table_find(Table* table, uint32_t key) {
  void* root = get_page(table->pager, table->root_page_num);
  return get_node_type(root) == NODE_LEAF
    ? leaf_node_find(table, table->root_page_num, key)
    : internal_node_find(table, table->root_page_num, key);
}

Cursor* table_start(Table* table) {
  Cursor* cursor = table_find(table, 0);
  void* node = get_page(table->pager, cursor->page_num);
  cursor->end_of_table = (*leaf_node_num_cells(node) == 0);
  return cursor;
}

void* cursor_value(Cursor* cursor) {
  void* page = get_page(cursor->table->pager, cursor->page_num);
  return leaf_node_value(page, cursor->cell_num);
}

void cursor_advance(Cursor* cursor) {
  void* node = get_page(cursor->table->pager, cursor->page_num);
  cursor->cell_num++;
  if (cursor->cell_num >= *leaf_node_num_cells(node)) {
    uint32_t next = *leaf_node_next_leaf(node);
    if (next == 0) cursor->end_of_table = true;
    else { cursor->page_num = next; cursor->cell_num = 0; cursor->end_of_table = false; }
  }
}

/* ============================================================
 * B+ tree insert with splits
 * ============================================================ */

static void create_new_root(Table* table, uint32_t right_child_page_num) {
  void* root        = get_page(table->pager, table->root_page_num);
  void* right_child = get_page(table->pager, right_child_page_num);
  uint32_t left_child_page_num = get_unused_page_num(table->pager);
  void* left_child  = get_page(table->pager, left_child_page_num);

  if (get_node_type(root) == NODE_INTERNAL) {
    initialize_internal_node(right_child);
    initialize_internal_node(left_child);
  }

  memcpy(left_child, root, PAGE_SIZE);
  set_node_root(left_child, false);

  if (get_node_type(left_child) == NODE_INTERNAL) {
    void* child;
    for (uint32_t i = 0; i < *internal_node_num_keys(left_child); i++) {
      child = get_page(table->pager, *internal_node_child(left_child, i));
      *node_parent(child) = left_child_page_num;
    }
    child = get_page(table->pager, *internal_node_right_child(left_child));
    *node_parent(child) = left_child_page_num;
  }

  initialize_internal_node(root);
  set_node_root(root, true);
  *internal_node_num_keys(root) = 1;
  *internal_node_child(root, 0) = left_child_page_num;
  *internal_node_key(root, 0)   = get_node_max_key(table->pager, left_child);
  *internal_node_right_child(root) = right_child_page_num;
  *node_parent(left_child)  = table->root_page_num;
  *node_parent(right_child) = table->root_page_num;
}

static void update_internal_node_key(void* node, uint32_t old_key, uint32_t new_key) {
  uint32_t num_keys = *internal_node_num_keys(node);
  uint32_t min = 0, max = num_keys;
  while (min != max) {
    uint32_t mid = (min + max) / 2;
    if (*internal_node_key(node, mid) >= old_key) max = mid; else min = mid + 1;
  }
  *internal_node_key(node, min) = new_key;
}

void internal_node_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num) {
  void* parent    = get_page(table->pager, parent_page_num);
  void* child     = get_page(table->pager, child_page_num);
  uint32_t child_max_key      = get_node_max_key(table->pager, child);
  uint32_t num_keys = *internal_node_num_keys(parent);
  uint32_t index  = 0;
  { uint32_t min = 0, max = num_keys;
    while (min != max) { uint32_t mid=(min+max)/2;
      if (*internal_node_key(parent,mid) >= child_max_key) max=mid; else min=mid+1; }
    index = min; }

  if (num_keys >= INTERNAL_NODE_MAX_CELLS) {
    internal_node_split_and_insert(table, parent_page_num, child_page_num);
    return;
  }

  uint32_t right_child_page_num = *internal_node_right_child(parent);
  if (right_child_page_num == INVALID_PAGE_NUM) {
    *internal_node_right_child(parent) = child_page_num;
    return;
  }

  void* right_child = get_page(table->pager, right_child_page_num);
  *internal_node_num_keys(parent) = num_keys + 1;

  if (child_max_key > get_node_max_key(table->pager, right_child)) {
    *internal_node_child(parent, num_keys) = right_child_page_num;
    *internal_node_key(parent, num_keys)   = get_node_max_key(table->pager, right_child);
    *internal_node_right_child(parent)     = child_page_num;
  } else {
    for (uint32_t i = num_keys; i > index; i--)
      memcpy(internal_node_cell(parent, i), internal_node_cell(parent, i - 1),
             INTERNAL_NODE_CELL_SIZE);
    *internal_node_child(parent, index) = child_page_num;
    *internal_node_key(parent, index)   = child_max_key;
  }
}

void internal_node_split_and_insert(Table* table, uint32_t parent_page_num,
                                    uint32_t child_page_num) {
  uint32_t old_page_num = parent_page_num;
  void* old_node  = get_page(table->pager, parent_page_num);
  uint32_t old_max = get_node_max_key(table->pager, old_node);
  void* child     = get_page(table->pager, child_page_num);
  uint32_t child_max = get_node_max_key(table->pager, child);
  uint32_t new_page_num = get_unused_page_num(table->pager);
  uint32_t splitting_root = is_node_root(old_node);
  void* parent;
  void* new_node;

  if (splitting_root) {
    create_new_root(table, new_page_num);
    parent      = get_page(table->pager, table->root_page_num);
    old_page_num = *internal_node_child(parent, 0);
    old_node    = get_page(table->pager, old_page_num);
  } else {
    parent   = get_page(table->pager, *node_parent(old_node));
    new_node = get_page(table->pager, new_page_num);
    initialize_internal_node(new_node);
  }

  uint32_t* old_num_keys  = internal_node_num_keys(old_node);
  uint32_t cur_page_num   = *internal_node_right_child(old_node);
  void* cur               = get_page(table->pager, cur_page_num);

  internal_node_insert(table, new_page_num, cur_page_num);
  *node_parent(cur) = new_page_num;
  *internal_node_right_child(old_node) = INVALID_PAGE_NUM;

  for (int i = INTERNAL_NODE_MAX_CELLS - 1; i > INTERNAL_NODE_MAX_CELLS / 2; i--) {
    cur_page_num = *internal_node_child(old_node, i);
    cur = get_page(table->pager, cur_page_num);
    internal_node_insert(table, new_page_num, cur_page_num);
    *node_parent(cur) = new_page_num;
    (*old_num_keys)--;
  }

  *internal_node_right_child(old_node) = *internal_node_child(old_node, *old_num_keys - 1);
  (*old_num_keys)--;

  uint32_t max_after_split = get_node_max_key(table->pager, old_node);
  uint32_t dest_page_num = child_max < max_after_split ? old_page_num : new_page_num;
  internal_node_insert(table, dest_page_num, child_page_num);
  *node_parent(child) = dest_page_num;

  update_internal_node_key(parent, old_max, get_node_max_key(table->pager, old_node));

  if (!splitting_root) {
    internal_node_insert(table, *node_parent(old_node), new_page_num);
    *node_parent(new_node) = *node_parent(old_node);
  }
}

void leaf_node_split_and_insert(Cursor* cursor, uint32_t key, Row* value);

void leaf_node_insert(Cursor* cursor, uint32_t key, Row* value) {
  void* node = get_page(cursor->table->pager, cursor->page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);

  if (num_cells >= LEAF_NODE_MAX_CELLS) {
    leaf_node_split_and_insert(cursor, key, value);
    return;
  }

  if (cursor->cell_num < num_cells) {
    for (uint32_t i = num_cells; i > cursor->cell_num; i--)
      memcpy(leaf_node_cell(node, i), leaf_node_cell(node, i - 1), LEAF_NODE_CELL_SIZE);
  }

  (*leaf_node_num_cells(node))++;
  *leaf_node_key(node, cursor->cell_num) = key;
  serialize_row(value, leaf_node_value(node, cursor->cell_num));
}

/* Forward declaration needed because leaf and internal splits call each other. */
void leaf_node_split_and_insert(Cursor* cursor, uint32_t key, Row* value) {
  void* old_node = get_page(cursor->table->pager, cursor->page_num);
  uint32_t old_max = get_node_max_key(cursor->table->pager, old_node);
  uint32_t new_page_num = get_unused_page_num(cursor->table->pager);
  void* new_node = get_page(cursor->table->pager, new_page_num);
  initialize_leaf_node(new_node);
  *node_parent(new_node)        = *node_parent(old_node);
  *leaf_node_next_leaf(new_node) = *leaf_node_next_leaf(old_node);
  *leaf_node_next_leaf(old_node) = new_page_num;

  for (int32_t i = (int32_t)LEAF_NODE_MAX_CELLS; i >= 0; i--) {
    void* dest_node = (i >= (int32_t)LEAF_NODE_LEFT_SPLIT_COUNT) ? new_node : old_node;
    uint32_t idx    = (uint32_t)(i % LEAF_NODE_LEFT_SPLIT_COUNT);
    void* dest      = leaf_node_cell(dest_node, idx);
    if ((uint32_t)i == cursor->cell_num) {
      serialize_row(value, leaf_node_value(dest_node, idx));
      *leaf_node_key(dest_node, idx) = key;
    } else if ((uint32_t)i > cursor->cell_num) {
      memcpy(dest, leaf_node_cell(old_node, i - 1), LEAF_NODE_CELL_SIZE);
    } else {
      memcpy(dest, leaf_node_cell(old_node, i), LEAF_NODE_CELL_SIZE);
    }
  }

  *leaf_node_num_cells(old_node) = LEAF_NODE_LEFT_SPLIT_COUNT;
  *leaf_node_num_cells(new_node) = LEAF_NODE_RIGHT_SPLIT_COUNT;

  if (is_node_root(old_node)) {
    create_new_root(cursor->table, new_page_num);
  } else {
    uint32_t parent_page_num = *node_parent(old_node);
    uint32_t new_max = get_node_max_key(cursor->table->pager, old_node);
    void* parent = get_page(cursor->table->pager, parent_page_num);
    update_internal_node_key(parent, old_max, new_max);
    internal_node_insert(cursor->table, parent_page_num, new_page_num);
  }
}

/* ============================================================
 * Debug / meta-command helpers
 * ============================================================ */

void print_row(Row* row) {
  db_output("(%d, %s, %s)\n", row->id, row->username, row->email);
}

void print_constants(void) {
  db_output("ROW_SIZE: %d\n",                 ROW_SIZE);
  db_output("COMMON_NODE_HEADER_SIZE: %d\n",  COMMON_NODE_HEADER_SIZE);
  db_output("LEAF_NODE_HEADER_SIZE: %d\n",    LEAF_NODE_HEADER_SIZE);
  db_output("LEAF_NODE_CELL_SIZE: %d\n",      LEAF_NODE_CELL_SIZE);
  db_output("LEAF_NODE_SPACE_FOR_CELLS: %d\n",LEAF_NODE_SPACE_FOR_CELLS);
  db_output("LEAF_NODE_MAX_CELLS: %d\n",      LEAF_NODE_MAX_CELLS);
}

static void indent(uint32_t level) {
  for (uint32_t i = 0; i < level; i++) db_output("  ");
}

void print_tree(Pager* pager, uint32_t page_num, uint32_t indentation_level) {
  void* node = get_page(pager, page_num);
  switch (get_node_type(node)) {
    case NODE_LEAF: {
      uint32_t n = *leaf_node_num_cells(node);
      indent(indentation_level);
      db_output("- leaf (size %d)\n", n);
      for (uint32_t i = 0; i < n; i++) {
        indent(indentation_level + 1);
        db_output("- %d\n", *leaf_node_key(node, i));
      }
      break;
    }
    case NODE_INTERNAL: {
      uint32_t n = *internal_node_num_keys(node);
      indent(indentation_level);
      db_output("- internal (size %d)\n", n);
      if (n > 0) {
        for (uint32_t i = 0; i < n; i++) {
          print_tree(pager, *internal_node_child(node, i), indentation_level + 1);
          indent(indentation_level + 1);
          db_output("- key %d\n", *internal_node_key(node, i));
        }
        print_tree(pager, *internal_node_right_child(node), indentation_level + 1);
      }
      break;
    }
  }
}
