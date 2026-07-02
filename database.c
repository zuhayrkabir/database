#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  typedef HANDLE db_file_t;
  #define DB_INVALID_FILE INVALID_HANDLE_VALUE
  typedef SOCKET sock_t;
  #define SOCK_INVALID  INVALID_SOCKET
  #define sock_close    closesocket
  #define sock_error    WSAGetLastError()
  /* Cross-platform mutex (writer lock for the whole DB). */
  typedef CRITICAL_SECTION db_mutex_t;
  #define mutex_init(m)    InitializeCriticalSection(m)
  #define mutex_lock(m)    EnterCriticalSection(m)
  #define mutex_unlock(m)  LeaveCriticalSection(m)
  #define mutex_destroy(m) DeleteCriticalSection(m)
  /* Cross-platform thread. */
  typedef HANDLE db_thread_t;
#else
  #include <fcntl.h>
  #include <unistd.h>
  #include <sys/stat.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <pthread.h>
  typedef int db_file_t;
  #define DB_INVALID_FILE (-1)
  typedef int sock_t;
  #define SOCK_INVALID  (-1)
  #define sock_close    close
  #define sock_error    errno
  /* Cross-platform mutex. */
  typedef pthread_mutex_t db_mutex_t;
  #define mutex_init(m)    pthread_mutex_init(m, NULL)
  #define mutex_lock(m)    pthread_mutex_lock(m)
  #define mutex_unlock(m)  pthread_mutex_unlock(m)
  #define mutex_destroy(m) pthread_mutex_destroy(m)
  /* Cross-platform thread. */
  typedef pthread_t db_thread_t;
#endif

/* Global database lock — one command executes at a time.
   Clients serialize here; g_out_buf and g_stats are safe without
   additional protection because they're only touched under this lock. */
static db_mutex_t g_db_lock;

/* ============================================================
 * Global stats — counters incremented as queries execute.
 * start_time is set once in db_open so uptime can be computed.
 * ============================================================ */
typedef struct {
  uint64_t total_queries;
  uint64_t rows_inserted;
  uint64_t rows_deleted;
  uint64_t rows_updated;
  time_t   start_time;
} DbStats;

static DbStats g_stats = {0};

/* ============================================================
 * Output capture — lets server mode redirect query output to
 * the client socket instead of stdout.
 * ============================================================ */
#define OUTPUT_BUF_SIZE (256 * 1024)

static char   g_out_buf[OUTPUT_BUF_SIZE];
static size_t g_out_len  = 0;
static bool   g_capture  = false;

/* Use db_output() for any text that clients should receive.
   Use printf() directly for server-side logs (WAL, file errors). */
static void db_output(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  if (g_capture) {
    g_out_len += (size_t)vsnprintf(
        g_out_buf + g_out_len,
        OUTPUT_BUF_SIZE - g_out_len,
        fmt, args);
  } else {
    vprintf(fmt, args);
  }
  va_end(args);
}

typedef struct {
  char* buffer;
  size_t buffer_length;
  size_t input_length;
} InputBuffer;

typedef enum {
  EXECUTE_SUCCESS,
  EXECUTE_SUCCESS_SILENT,  /* operation printed its own message */
  EXECUTE_DUPLICATE_KEY,
  EXECUTE_TABLE_FULL
} ExecuteResult;

typedef enum {
  META_COMMAND_SUCCESS,
  META_COMMAND_UNRECOGNIZED_COMMAND
} MetaCommandResult;

typedef enum {
  PREPARE_SUCCESS,
  PREPARE_NEGATIVE_ID,
  PREPARE_STRING_TOO_LONG,
  PREPARE_SYNTAX_ERROR,
  PREPARE_UNRECOGNIZED_STATEMENT
} PrepareResult;

typedef enum {
  STATEMENT_INSERT, STATEMENT_SELECT, STATEMENT_DELETE, STATEMENT_UPDATE,
  STATEMENT_BEGIN, STATEMENT_COMMIT, STATEMENT_ROLLBACK,
  STATEMENT_STATS
} StatementType;

#define COLUMN_USERNAME_SIZE 32
#define COLUMN_EMAIL_SIZE 255
typedef struct {
  uint32_t id;
  char username[COLUMN_USERNAME_SIZE + 1];
  char email[COLUMN_EMAIL_SIZE + 1];
} Row;

typedef enum { OP_EQ, OP_GT, OP_LT, OP_GTE, OP_LTE } Operator;

typedef struct {
  bool has_condition;
  Operator op;
  uint32_t value;
} WhereClause;

typedef struct {
  StatementType type;
  Row row_to_insert;
  WhereClause where;
  /* for UPDATE: which fields to change */
  bool update_username;
  bool update_email;
  char new_username[COLUMN_USERNAME_SIZE + 1];
  char new_email[COLUMN_EMAIL_SIZE + 1];
  /* filled in by execute_* so process_command can update stats */
  uint32_t rows_affected;
} Statement;

#define size_of_attribute(Struct, Attribute) sizeof(((Struct*)0)->Attribute)

#define ID_SIZE         size_of_attribute(Row, id)
#define USERNAME_SIZE   size_of_attribute(Row, username)
#define EMAIL_SIZE      size_of_attribute(Row, email)
#define ID_OFFSET       0
#define USERNAME_OFFSET (ID_OFFSET + ID_SIZE)
#define EMAIL_OFFSET    (USERNAME_OFFSET + USERNAME_SIZE)
#define ROW_SIZE        (ID_SIZE + USERNAME_SIZE + EMAIL_SIZE)

#define PAGE_SIZE       4096
#define TABLE_MAX_PAGES 100
#define INVALID_PAGE_NUM UINT32_MAX

typedef struct {
  bool     active;
  uint32_t saved_num_pages;
  bool     had_page[TABLE_MAX_PAGES];   /* which pages existed at BEGIN */
  void*    snapshots[TABLE_MAX_PAGES];  /* copies of page data at BEGIN */
} Transaction;

#define CACHE_SIZE 32  /* max pages held in memory; pages pinned mid-command are never evicted */
#define LRU_NONE   (-1) /* sentinel: no neighbour in LRU list */

typedef struct {
  db_file_t   file_handle;
  uint32_t    file_length;
  uint32_t    num_pages;
  void*       pages[TABLE_MAX_PAGES];
  char        wal_filename[260];
  char        log_filename[260];
  Transaction txn;

  /* LRU cache bookkeeping */
  uint32_t cache_count;                  /* pages currently in memory */
  int32_t  lru_head;                     /* most-recently-used page_num */
  int32_t  lru_tail;                     /* least-recently-used page_num */
  int32_t  lru_prev[TABLE_MAX_PAGES];    /* previous node in LRU list */
  int32_t  lru_next[TABLE_MAX_PAGES];    /* next node in LRU list */

  /* Stats */
  uint64_t stat_hits;
  uint64_t stat_misses;
  uint64_t stat_evictions;

  /* Pin counts — incremented by get_page, zeroed after each command.
     lru_evict_one skips any page with pin_count > 0. */
  uint32_t pin_count[TABLE_MAX_PAGES];
} Pager;

typedef struct {
  Pager* pager;
  uint32_t root_page_num;
} Table;

typedef struct {
  Table* table;
  uint32_t page_num;
  uint32_t cell_num;
  bool end_of_table;
} Cursor;

typedef enum { NODE_INTERNAL, NODE_LEAF } NodeType;

/*
 * Common Node Header Layout
 */
#define NODE_TYPE_SIZE          sizeof(uint8_t)
#define NODE_TYPE_OFFSET        0
#define IS_ROOT_SIZE            sizeof(uint8_t)
#define IS_ROOT_OFFSET          (NODE_TYPE_OFFSET + NODE_TYPE_SIZE)
#define PARENT_POINTER_SIZE     sizeof(uint32_t)
#define PARENT_POINTER_OFFSET   (IS_ROOT_OFFSET + IS_ROOT_SIZE)
#define COMMON_NODE_HEADER_SIZE (NODE_TYPE_SIZE + IS_ROOT_SIZE + PARENT_POINTER_SIZE)

/*
 * Leaf Node Header Layout
 */
#define LEAF_NODE_NUM_CELLS_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NUM_CELLS_OFFSET COMMON_NODE_HEADER_SIZE
#define LEAF_NODE_NEXT_LEAF_SIZE   sizeof(uint32_t)
#define LEAF_NODE_NEXT_LEAF_OFFSET (LEAF_NODE_NUM_CELLS_OFFSET + LEAF_NODE_NUM_CELLS_SIZE)
#define LEAF_NODE_HEADER_SIZE      (COMMON_NODE_HEADER_SIZE + LEAF_NODE_NUM_CELLS_SIZE + LEAF_NODE_NEXT_LEAF_SIZE)

/*
 * Leaf Node Body Layout
 */
#define LEAF_NODE_KEY_SIZE           sizeof(uint32_t)
#define LEAF_NODE_KEY_OFFSET         0
#define LEAF_NODE_VALUE_SIZE         ROW_SIZE
#define LEAF_NODE_VALUE_OFFSET       (LEAF_NODE_KEY_OFFSET + LEAF_NODE_KEY_SIZE)
#define LEAF_NODE_CELL_SIZE          (LEAF_NODE_KEY_SIZE + LEAF_NODE_VALUE_SIZE)
#define LEAF_NODE_SPACE_FOR_CELLS    (PAGE_SIZE - LEAF_NODE_HEADER_SIZE)
#define LEAF_NODE_MAX_CELLS          (LEAF_NODE_SPACE_FOR_CELLS / LEAF_NODE_CELL_SIZE)
#define LEAF_NODE_RIGHT_SPLIT_COUNT  ((LEAF_NODE_MAX_CELLS + 1) / 2)
#define LEAF_NODE_LEFT_SPLIT_COUNT   ((LEAF_NODE_MAX_CELLS + 1) - LEAF_NODE_RIGHT_SPLIT_COUNT)

/*
 * Internal Node Header Layout
 */
#define INTERNAL_NODE_NUM_KEYS_SIZE      sizeof(uint32_t)
#define INTERNAL_NODE_NUM_KEYS_OFFSET    COMMON_NODE_HEADER_SIZE
#define INTERNAL_NODE_RIGHT_CHILD_SIZE   sizeof(uint32_t)
#define INTERNAL_NODE_RIGHT_CHILD_OFFSET (INTERNAL_NODE_NUM_KEYS_OFFSET + INTERNAL_NODE_NUM_KEYS_SIZE)
#define INTERNAL_NODE_HEADER_SIZE        (COMMON_NODE_HEADER_SIZE + INTERNAL_NODE_NUM_KEYS_SIZE + INTERNAL_NODE_RIGHT_CHILD_SIZE)

/*
 * Internal Node Body Layout
 */
#define INTERNAL_NODE_KEY_SIZE   sizeof(uint32_t)
#define INTERNAL_NODE_CHILD_SIZE sizeof(uint32_t)
#define INTERNAL_NODE_CELL_SIZE  (INTERNAL_NODE_CHILD_SIZE + INTERNAL_NODE_KEY_SIZE)
/* Keep this small for testing */
#define INTERNAL_NODE_MAX_CELLS  3

/* Forward declarations */
static void db_write_page(db_file_t db_fd, uint32_t page_num, const void* page_data);
void* get_page(Pager* pager, uint32_t page_num);
void print_tree(Pager* pager, uint32_t page_num, uint32_t indentation_level);
void internal_node_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num);
void internal_node_split_and_insert(Table* table, uint32_t parent_page_num, uint32_t child_page_num);
void serialize_row(Row* source, void* destination);
void deserialize_row(void* source, Row* destination);

uint32_t* node_parent(void* node) { 
  return (uint32_t*)((char*)node + PARENT_POINTER_OFFSET); 
}

bool is_node_root(void* node) {
  uint8_t value = *((uint8_t*)((char*)node + IS_ROOT_OFFSET));
  return (bool)value;
}

void set_node_root(void* node, bool is_root) {
  uint8_t value = is_root;
  *((uint8_t*)((char*)node + IS_ROOT_OFFSET)) = value;
}

NodeType get_node_type(void* node) {
  uint8_t value = *((uint8_t*)((char*)node + NODE_TYPE_OFFSET));
  return (NodeType)value;
}

void set_node_type(void* node, NodeType type) {
  uint8_t value = type;
  *((uint8_t*)((char*)node + NODE_TYPE_OFFSET)) = value;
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
  } else if (child_num == num_keys) {
    uint32_t* right_child = internal_node_right_child(node);
    if (*right_child == INVALID_PAGE_NUM) {
      printf("Tried to access right child of node, but was invalid page\n");
      exit(EXIT_FAILURE);
    }
    return right_child;
  } else {
    uint32_t* child = internal_node_cell(node, child_num);
    if (*child == INVALID_PAGE_NUM) {
      printf("Tried to access child %d of node, but was invalid page\n", child_num);
      exit(EXIT_FAILURE);
    }
    return child;
  }
}

uint32_t* internal_node_key(void* node, uint32_t key_num) {
  return (uint32_t*)((char*)internal_node_cell(node, key_num) + 
         INTERNAL_NODE_CHILD_SIZE);
}

void initialize_internal_node(void* node) {
  set_node_type(node, NODE_INTERNAL);
  set_node_root(node, false);
  *internal_node_num_keys(node) = 0;
  *internal_node_right_child(node) = INVALID_PAGE_NUM;
}

uint32_t get_node_max_key(Pager* pager, void* node) {
  if (get_node_type(node) == NODE_LEAF) {
    return *leaf_node_key(node, *leaf_node_num_cells(node) - 1);
  }
  void* right_child = get_page(pager, *internal_node_right_child(node));
  return get_node_max_key(pager, right_child);
}

uint32_t get_unused_page_num(Pager* pager) { 
  return pager->num_pages; 
}

void create_new_root(Table* table, uint32_t right_child_page_num) {
  void* root = get_page(table->pager, table->root_page_num);
  void* right_child = get_page(table->pager, right_child_page_num);
  uint32_t left_child_page_num = get_unused_page_num(table->pager);
  void* left_child = get_page(table->pager, left_child_page_num);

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
  uint32_t left_child_max_key = get_node_max_key(table->pager, left_child);
  *internal_node_key(root, 0) = left_child_max_key;
  *internal_node_right_child(root) = right_child_page_num;
  *node_parent(left_child) = table->root_page_num;
  *node_parent(right_child) = table->root_page_num;
}

uint32_t internal_node_find_child(void* node, uint32_t key) {
  uint32_t num_keys = *internal_node_num_keys(node);
  uint32_t min_index = 0;
  uint32_t max_index = num_keys;

  while (min_index != max_index) {
    uint32_t index = (min_index + max_index) / 2;
    uint32_t key_to_right = *internal_node_key(node, index);
    if (key_to_right >= key) {
      max_index = index;
    } else {
      min_index = index + 1;
    }
  }
  return min_index;
}

void update_internal_node_key(void* node, uint32_t old_key, uint32_t new_key) {
  uint32_t old_child_index = internal_node_find_child(node, old_key);
  *internal_node_key(node, old_child_index) = new_key;
}

void internal_node_insert(Table* table, uint32_t parent_page_num,
                          uint32_t child_page_num) {
  void* parent = get_page(table->pager, parent_page_num);
  void* child = get_page(table->pager, child_page_num);
  uint32_t child_max_key = get_node_max_key(table->pager, child);
  uint32_t index = internal_node_find_child(parent, child_max_key);
  uint32_t original_num_keys = *internal_node_num_keys(parent);

  if (original_num_keys >= INTERNAL_NODE_MAX_CELLS) {
    internal_node_split_and_insert(table, parent_page_num, child_page_num);
    return;
  }

  uint32_t right_child_page_num = *internal_node_right_child(parent);
  if (right_child_page_num == INVALID_PAGE_NUM) {
    *internal_node_right_child(parent) = child_page_num;
    return;
  }

  void* right_child = get_page(table->pager, right_child_page_num);
  *internal_node_num_keys(parent) = original_num_keys + 1;

  if (child_max_key > get_node_max_key(table->pager, right_child)) {
    *internal_node_child(parent, original_num_keys) = right_child_page_num;
    *internal_node_key(parent, original_num_keys) =
        get_node_max_key(table->pager, right_child);
    *internal_node_right_child(parent) = child_page_num;
  } else {
    for (uint32_t i = original_num_keys; i > index; i--) {
      void* destination = internal_node_cell(parent, i);
      void* source = internal_node_cell(parent, i - 1);
      memcpy(destination, source, INTERNAL_NODE_CELL_SIZE);
    }
    *internal_node_child(parent, index) = child_page_num;
    *internal_node_key(parent, index) = child_max_key;
  }
}

void internal_node_split_and_insert(Table* table, uint32_t parent_page_num,
                          uint32_t child_page_num) {
  uint32_t old_page_num = parent_page_num;
  void* old_node = get_page(table->pager, parent_page_num);
  uint32_t old_max = get_node_max_key(table->pager, old_node);
  void* child = get_page(table->pager, child_page_num);
  uint32_t child_max = get_node_max_key(table->pager, child);
  uint32_t new_page_num = get_unused_page_num(table->pager);
  uint32_t splitting_root = is_node_root(old_node);
  void* parent;
  void* new_node;

  if (splitting_root) {
    create_new_root(table, new_page_num);
    parent = get_page(table->pager, table->root_page_num);
    old_page_num = *internal_node_child(parent, 0);
    old_node = get_page(table->pager, old_page_num);
  } else {
    parent = get_page(table->pager, *node_parent(old_node));
    new_node = get_page(table->pager, new_page_num);
    initialize_internal_node(new_node);
  }

  uint32_t* old_num_keys = internal_node_num_keys(old_node);
  uint32_t cur_page_num = *internal_node_right_child(old_node);
  void* cur = get_page(table->pager, cur_page_num);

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
  uint32_t destination_page_num = child_max < max_after_split ? old_page_num : new_page_num;

  internal_node_insert(table, destination_page_num, child_page_num);
  *node_parent(child) = destination_page_num;

  update_internal_node_key(parent, old_max, get_node_max_key(table->pager, old_node));

  if (!splitting_root) {
    internal_node_insert(table, *node_parent(old_node), new_page_num);
    *node_parent(new_node) = *node_parent(old_node);
  }
}

void leaf_node_split_and_insert(Cursor* cursor, uint32_t key, Row* value) {
  void* old_node = get_page(cursor->table->pager, cursor->page_num);
  uint32_t old_max = get_node_max_key(cursor->table->pager, old_node);
  uint32_t new_page_num = get_unused_page_num(cursor->table->pager);
  void* new_node = get_page(cursor->table->pager, new_page_num);
  initialize_leaf_node(new_node);
  *node_parent(new_node) = *node_parent(old_node);
  *leaf_node_next_leaf(new_node) = *leaf_node_next_leaf(old_node);
  *leaf_node_next_leaf(old_node) = new_page_num;

  for (int32_t i = LEAF_NODE_MAX_CELLS; i >= 0; i--) {
    void* destination_node;
    if (i >= LEAF_NODE_LEFT_SPLIT_COUNT) {
      destination_node = new_node;
    } else {
      destination_node = old_node;
    }
    uint32_t index_within_node = i % LEAF_NODE_LEFT_SPLIT_COUNT;
    void* destination = leaf_node_cell(destination_node, index_within_node);

    if (i == cursor->cell_num) {
      serialize_row(value, leaf_node_value(destination_node, index_within_node));
      *leaf_node_key(destination_node, index_within_node) = key;
    } else if (i > cursor->cell_num) {
      memcpy(destination, leaf_node_cell(old_node, i - 1), LEAF_NODE_CELL_SIZE);
    } else {
      memcpy(destination, leaf_node_cell(old_node, i), LEAF_NODE_CELL_SIZE);
    }
  }

  *(leaf_node_num_cells(old_node)) = LEAF_NODE_LEFT_SPLIT_COUNT;
  *(leaf_node_num_cells(new_node)) = LEAF_NODE_RIGHT_SPLIT_COUNT;

  if (is_node_root(old_node)) {
    return create_new_root(cursor->table, new_page_num);
  } else {
    uint32_t parent_page_num = *node_parent(old_node);
    uint32_t new_max = get_node_max_key(cursor->table->pager, old_node);
    void* parent = get_page(cursor->table->pager, parent_page_num);
    update_internal_node_key(parent, old_max, new_max);
    internal_node_insert(cursor->table, parent_page_num, new_page_num);
    return;
  }
}

void print_constants() {
  db_output("ROW_SIZE: %d\n", ROW_SIZE);
  db_output("COMMON_NODE_HEADER_SIZE: %d\n", COMMON_NODE_HEADER_SIZE);
  db_output("LEAF_NODE_HEADER_SIZE: %d\n", LEAF_NODE_HEADER_SIZE);
  db_output("LEAF_NODE_CELL_SIZE: %d\n", LEAF_NODE_CELL_SIZE);
  db_output("LEAF_NODE_SPACE_FOR_CELLS: %d\n", LEAF_NODE_SPACE_FOR_CELLS);
  db_output("LEAF_NODE_MAX_CELLS: %d\n", LEAF_NODE_MAX_CELLS);
}

void indent(uint32_t level) {
  for (uint32_t i = 0; i < level; i++) db_output("  ");
}

void print_tree(Pager* pager, uint32_t page_num, uint32_t indentation_level) {
  void* node = get_page(pager, page_num);
  uint32_t num_keys, child;

  switch (get_node_type(node)) {
    case (NODE_LEAF):
      num_keys = *leaf_node_num_cells(node);
      indent(indentation_level);
      db_output("- leaf (size %d)\n", num_keys);
      for (uint32_t i = 0; i < num_keys; i++) {
        indent(indentation_level + 1);
        db_output("- %d\n", *leaf_node_key(node, i));
      }
      break;
    case (NODE_INTERNAL):
      num_keys = *internal_node_num_keys(node);
      indent(indentation_level);
      db_output("- internal (size %d)\n", num_keys);
      if (num_keys > 0) {
        for (uint32_t i = 0; i < num_keys; i++) {
          child = *internal_node_child(node, i);
          print_tree(pager, child, indentation_level + 1);
          indent(indentation_level + 1);
          db_output("- key %d\n", *internal_node_key(node, i));
        }
        child = *internal_node_right_child(node);
        print_tree(pager, child, indentation_level + 1);
      }
      break;
  }
}

void print_row(Row* row) {
  db_output("(%d, %s, %s)\n", row->id, row->username, row->email);
}

void serialize_row(Row* source, void* destination) {
  char* dst = (char*)destination;
  memcpy(dst + ID_OFFSET, &(source->id), ID_SIZE);
  memcpy(dst + USERNAME_OFFSET, &(source->username), USERNAME_SIZE);
  memcpy(dst + EMAIL_OFFSET, &(source->email), EMAIL_SIZE);
}

void deserialize_row(void* source, Row* destination) {
  char* src = (char*)source;
  memcpy(&(destination->id), src + ID_OFFSET, ID_SIZE);
  memcpy(&(destination->username), src + USERNAME_OFFSET, USERNAME_SIZE);
  memcpy(&(destination->email), src + EMAIL_OFFSET, EMAIL_SIZE);
}

/* ============================================================
 * LRU page cache
 *
 * Doubly-linked list ordered by recency:
 *   lru_head → [most recent] ↔ … ↔ [least recent] ← lru_tail
 *
 * get_page:  cache hit  → touch (move to head), return pointer.
 *            cache miss → evict LRU if full, load from disk, push head.
 * Eviction:  write page to disk, free memory, remove from list.
 *
 * Eviction is skipped inside transactions to avoid writing
 * uncommitted data to disk mid-operation.
 * ============================================================ */

static void lru_remove(Pager* pager, uint32_t pn) {
  int32_t prev = pager->lru_prev[pn];
  int32_t next = pager->lru_next[pn];

  if (prev != LRU_NONE) pager->lru_next[prev] = next;
  else                  pager->lru_head        = next;

  if (next != LRU_NONE) pager->lru_prev[next] = prev;
  else                  pager->lru_tail        = prev;

  pager->lru_prev[pn] = LRU_NONE;
  pager->lru_next[pn] = LRU_NONE;
}

static void lru_push_head(Pager* pager, uint32_t pn) {
  pager->lru_prev[pn] = LRU_NONE;
  pager->lru_next[pn] = pager->lru_head;

  if (pager->lru_head != LRU_NONE) pager->lru_prev[pager->lru_head] = (int32_t)pn;
  else                              pager->lru_tail = (int32_t)pn;

  pager->lru_head = (int32_t)pn;
}

static void lru_touch(Pager* pager, uint32_t pn) {
  lru_remove(pager, pn);
  lru_push_head(pager, pn);
}

/* Evict the least-recently-used *unpinned* page: flush to disk, free memory.
   Walks from tail toward head until an unpinned page is found.
   If all cached pages are pinned (mid-command), eviction is skipped gracefully. */
static void lru_evict_one(Pager* pager) {
  int32_t cursor = pager->lru_tail;
  while (cursor != LRU_NONE) {
    uint32_t candidate = (uint32_t)cursor;
    if (pager->pin_count[candidate] == 0) {
      if (pager->pages[candidate] != NULL) {
        db_write_page(pager->file_handle, candidate, pager->pages[candidate]);
        free(pager->pages[candidate]);
        pager->pages[candidate] = NULL;
      }
      lru_remove(pager, candidate);
      pager->cache_count--;
      pager->stat_evictions++;
      return;
    }
    cursor = pager->lru_prev[cursor];
  }
  /* All cached pages are pinned — cannot evict; cache grows beyond CACHE_SIZE
     for the duration of this command. Pins are released after the command. */
}

void* get_page(Pager* pager, uint32_t page_num) {
  if (page_num > TABLE_MAX_PAGES) {
    printf("Tried to fetch page number out of bounds. %d > %d\n", page_num,
           TABLE_MAX_PAGES);
    exit(EXIT_FAILURE);
  }

  if (pager->pages[page_num] != NULL) {
    /* Cache hit — move to head, pin, and return. */
    pager->stat_hits++;
    lru_touch(pager, page_num);
    pager->pin_count[page_num]++;
    return pager->pages[page_num];
  }

  /* Cache miss — evict LRU page if cache is full.
     Skip eviction during transactions: we must not write
     uncommitted pages to disk mid-operation. */
  pager->stat_misses++;
  if (pager->cache_count >= CACHE_SIZE && !pager->txn.active) {
    lru_evict_one(pager);
  }

  /* Load page into cache.
     Use pager->num_pages (not file_length) so evicted pages — which were
     written to disk by lru_evict_one but are not in the original file_length —
     are correctly reloaded rather than returned as uninitialized memory. */
  void* page = malloc(PAGE_SIZE);

  if (page_num < pager->num_pages) {
#ifdef _WIN32
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)page_num * PAGE_SIZE;
    if (!SetFilePointerEx(pager->file_handle, li, NULL, FILE_BEGIN)) {
      printf("Error seeking in file\n"); exit(EXIT_FAILURE);
    }
    DWORD bytes_read;
    if (!ReadFile(pager->file_handle, page, PAGE_SIZE, &bytes_read, NULL)) {
      printf("Error reading file\n"); exit(EXIT_FAILURE);
    }
#else
    if (lseek(pager->file_handle, (off_t)page_num * PAGE_SIZE, SEEK_SET) == -1) {
      printf("Error seeking in file\n"); exit(EXIT_FAILURE);
    }
    ssize_t bytes_read = read(pager->file_handle, page, PAGE_SIZE);
    if (bytes_read == -1) { printf("Error reading file\n"); exit(EXIT_FAILURE); }
#endif
  }

  pager->pages[page_num] = page;
  if (page_num >= pager->num_pages) pager->num_pages = page_num + 1;
  pager->cache_count++;
  pager->pin_count[page_num]++;
  lru_push_head(pager, page_num);

  return pager->pages[page_num];
}

Cursor* leaf_node_find(Table* table, uint32_t page_num, uint32_t key) {
  void* node = get_page(table->pager, page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);

  Cursor* cursor = malloc(sizeof(Cursor));
  cursor->table = table;
  cursor->page_num = page_num;

  uint32_t min_index = 0;
  uint32_t one_past_max_index = num_cells;
  while (one_past_max_index != min_index) {
    uint32_t index = (min_index + one_past_max_index) / 2;
    uint32_t key_at_index = *leaf_node_key(node, index);
    if (key == key_at_index) {
      cursor->cell_num = index;
      return cursor;
    }
    if (key < key_at_index) {
      one_past_max_index = index;
    } else {
      min_index = index + 1;
    }
  }

  cursor->cell_num = min_index;
  return cursor;
}

Cursor* internal_node_find(Table* table, uint32_t page_num, uint32_t key) {
  void* node = get_page(table->pager, page_num);
  uint32_t child_index = internal_node_find_child(node, key);
  uint32_t child_num = *internal_node_child(node, child_index);
  void* child = get_page(table->pager, child_num);
  switch (get_node_type(child)) {
    case NODE_LEAF:
      return leaf_node_find(table, child_num, key);
    case NODE_INTERNAL:
      return internal_node_find(table, child_num, key);
  }
  return NULL;
}

Cursor* table_find(Table* table, uint32_t key) {
  uint32_t root_page_num = table->root_page_num;
  void* root_node = get_page(table->pager, root_page_num);

  if (get_node_type(root_node) == NODE_LEAF) {
    return leaf_node_find(table, root_page_num, key);
  } else {
    return internal_node_find(table, root_page_num, key);
  }
}

Cursor* table_start(Table* table) {
  Cursor* cursor = table_find(table, 0);
  void* node = get_page(table->pager, cursor->page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);
  cursor->end_of_table = (num_cells == 0);
  return cursor;
}

void* cursor_value(Cursor* cursor) {
  uint32_t page_num = cursor->page_num;
  void* page = get_page(cursor->table->pager, page_num);
  return leaf_node_value(page, cursor->cell_num);
}

void cursor_advance(Cursor* cursor) {
  uint32_t page_num = cursor->page_num;
  void* node = get_page(cursor->table->pager, page_num);

  cursor->cell_num += 1;
  if (cursor->cell_num >= (*leaf_node_num_cells(node))) {
    uint32_t next_page_num = *leaf_node_next_leaf(node);
    if (next_page_num == 0) {
      cursor->end_of_table = true;
    } else {
      cursor->page_num = next_page_num;
      cursor->cell_num = 0;
      cursor->end_of_table = false;
    }
  }
}

/* ============================================================
 * Write-Ahead Log
 *
 * File format:
 *   [magic: 8 bytes "WALDB001"]
 *   [page_num: 4][page_data: PAGE_SIZE][checksum: 4]  ... repeated
 *
 * Checksum: simple sum of page_num + every byte in page_data.
 * A partial record (truncated by crash) will fail its checksum
 * and halt recovery — everything before that point is safe.
 * ============================================================ */

#define WAL_MAGIC     "WALDB001"
#define WAL_MAGIC_LEN 8

static uint32_t wal_checksum(uint32_t page_num, const void* data) {
  uint32_t sum = page_num;
  const uint8_t* b = (const uint8_t*)data;
  for (size_t i = 0; i < PAGE_SIZE; i++) sum += b[i];
  return sum;
}

/* Write one page record to an already-open WAL (positioned at end). */
static void wal_append(FILE* wal, uint32_t page_num, const void* page_data) {
  uint32_t checksum = wal_checksum(page_num, page_data);
  fwrite(&page_num,  sizeof(uint32_t), 1, wal);
  fwrite(page_data,  PAGE_SIZE,        1, wal);
  fwrite(&checksum,  sizeof(uint32_t), 1, wal);
  fflush(wal);
}

/* Write page_data to offset page_num*PAGE_SIZE in the main db file. */
static void db_write_page(db_file_t db_fd, uint32_t page_num, const void* page_data) {
#ifdef _WIN32
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)page_num * PAGE_SIZE;
  SetFilePointerEx(db_fd, li, NULL, FILE_BEGIN);
  DWORD written;
  WriteFile(db_fd, page_data, PAGE_SIZE, &written, NULL);
#else
  lseek(db_fd, (off_t)page_num * PAGE_SIZE, SEEK_SET);
  write(db_fd, page_data, PAGE_SIZE);
#endif
}

/*
 * Replay a WAL file into the main db file.
 * Called on startup when a leftover WAL is detected (crash recovery).
 * Returns the number of pages successfully replayed.
 */
static int wal_recover(const char* wal_filename, db_file_t db_fd) {
  FILE* wal = fopen(wal_filename, "rb");
  if (!wal) return 0;

  char magic[WAL_MAGIC_LEN];
  if (fread(magic, 1, WAL_MAGIC_LEN, wal) != WAL_MAGIC_LEN
      || memcmp(magic, WAL_MAGIC, WAL_MAGIC_LEN) != 0) {
    printf("[WAL] Recovery: invalid magic, skipping.\n");
    fclose(wal);
    return 0;
  }

  int recovered = 0;
  uint32_t page_num;
  uint8_t  page_data[PAGE_SIZE];
  uint32_t checksum;

  while (fread(&page_num, sizeof(uint32_t), 1, wal) == 1) {
    if (fread(page_data, PAGE_SIZE, 1, wal) != 1) break;
    if (fread(&checksum, sizeof(uint32_t), 1, wal) != 1) break;

    if (wal_checksum(page_num, page_data) != checksum) {
      printf("[WAL] Recovery: checksum mismatch at page %u — stopping here.\n", page_num);
      break;  /* partial write; everything before this is valid */
    }

    db_write_page(db_fd, page_num, page_data);
    recovered++;
  }

  fclose(wal);
  return recovered;
}

/*
 * Checkpoint: write all in-memory pages to the WAL first,
 * then apply them to the main db file, then delete the WAL.
 * If the process crashes between WAL write and db write,
 * the WAL will be replayed on the next startup.
 */
static void wal_checkpoint(Pager* pager) {
  /* Phase 1: write every live page to the WAL. */
  FILE* wal = fopen(pager->wal_filename, "wb");
  if (!wal) {
    printf("Could not create WAL file — aborting to protect data.\n");
    exit(EXIT_FAILURE);
  }
  fwrite(WAL_MAGIC, 1, WAL_MAGIC_LEN, wal);

  for (uint32_t i = 0; i < pager->num_pages; i++) {
    if (pager->pages[i] == NULL) continue;
    wal_append(wal, i, pager->pages[i]);
  }
  fflush(wal);
  fclose(wal);

  /* Phase 2: now safe to write to main db file. */
  for (uint32_t i = 0; i < pager->num_pages; i++) {
    if (pager->pages[i] == NULL) continue;
    db_write_page(pager->file_handle, i, pager->pages[i]);
  }

  /* Phase 3: WAL is no longer needed. */
  remove(pager->wal_filename);
}

/* ============================================================
 * Transaction support (BEGIN / COMMIT / ROLLBACK)
 *
 * BEGIN  — copies every in-memory page so ROLLBACK can restore them.
 * COMMIT — writes all pages to WAL then db (durable), frees snapshots.
 * ROLLBACK — restores pages from snapshots, discards pages added
 *            during the transaction, resets num_pages.
 *
 * Auto-commit: if no BEGIN was issued, .exit commits everything (current
 * behavior unchanged). Exiting with an open transaction auto-rolls back.
 * ============================================================ */

static void txn_begin(Pager* pager) {
  if (pager->txn.active) {
    db_output("Error: already in a transaction. COMMIT or ROLLBACK first.\n");
    return;
  }
  pager->txn.active = true;
  pager->txn.saved_num_pages = pager->num_pages;

  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->pages[i] != NULL) {
      pager->txn.snapshots[i] = malloc(PAGE_SIZE);
      memcpy(pager->txn.snapshots[i], pager->pages[i], PAGE_SIZE);
      pager->txn.had_page[i] = true;
    } else {
      pager->txn.snapshots[i] = NULL;
      pager->txn.had_page[i] = false;
    }
  }
  db_output("Transaction started.\n");
}

static void txn_free_snapshots(Pager* pager) {
  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->txn.snapshots[i] != NULL) {
      free(pager->txn.snapshots[i]);
      pager->txn.snapshots[i] = NULL;
    }
    pager->txn.had_page[i] = false;
  }
}

static void txn_rollback(Pager* pager) {
  if (!pager->txn.active) {
    db_output("Error: no active transaction.\n");
    return;
  }

  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->txn.had_page[i]) {
      /* Page existed before — restore its content. */
      if (pager->pages[i] == NULL) pager->pages[i] = malloc(PAGE_SIZE);
      memcpy(pager->pages[i], pager->txn.snapshots[i], PAGE_SIZE);
    } else {
      /* Page was allocated during the transaction — discard it. */
      if (pager->pages[i] != NULL) {
        free(pager->pages[i]);
        pager->pages[i] = NULL;
      }
    }
  }

  pager->num_pages = pager->txn.saved_num_pages;
  txn_free_snapshots(pager);
  pager->txn.active = false;
  db_output("Rolled back.\n");
}

static void txn_rollback_silent(Pager* pager) {
  /* Same as txn_rollback but no output — used on auto-rollback at exit. */
  if (!pager->txn.active) return;

  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->txn.had_page[i]) {
      if (pager->pages[i] == NULL) pager->pages[i] = malloc(PAGE_SIZE);
      memcpy(pager->pages[i], pager->txn.snapshots[i], PAGE_SIZE);
    } else {
      if (pager->pages[i] != NULL) { free(pager->pages[i]); pager->pages[i] = NULL; }
    }
  }

  pager->num_pages = pager->txn.saved_num_pages;
  txn_free_snapshots(pager);
  pager->txn.active = false;
}

static void txn_commit(Pager* pager) {
  if (!pager->txn.active) {
    db_output("Error: no active transaction.\n");
    return;
  }
  txn_free_snapshots(pager);
  pager->txn.active = false;
  wal_checkpoint(pager);
  db_output("Committed.\n");
}

Pager* pager_open(const char* filename) {
#ifdef _WIN32
  db_file_t fd = CreateFileA(
    filename,
    GENERIC_READ | GENERIC_WRITE,
    FILE_SHARE_READ | FILE_SHARE_WRITE,
    NULL,
    OPEN_ALWAYS,
    FILE_ATTRIBUTE_NORMAL,
    NULL
  );
  if (fd == DB_INVALID_FILE) {
    printf("Unable to open file\n");
    exit(EXIT_FAILURE);
  }
  LARGE_INTEGER file_size;
  if (!GetFileSizeEx(fd, &file_size)) {
    printf("Unable to get file size\n");
    exit(EXIT_FAILURE);
  }
  uint32_t file_length = (uint32_t)file_size.QuadPart;
#else
  db_file_t fd = open(filename, O_RDWR | O_CREAT, S_IRUSR | S_IWUSR);
  if (fd == DB_INVALID_FILE) {
    printf("Unable to open file\n");
    exit(EXIT_FAILURE);
  }
  off_t file_size = lseek(fd, 0, SEEK_END);
  if (file_size == -1) {
    printf("Unable to get file size\n");
    exit(EXIT_FAILURE);
  }
  uint32_t file_length = (uint32_t)file_size;
#endif

  /* Build WAL filename: "<db>.wal" */
  char wal_filename[260];
  snprintf(wal_filename, sizeof(wal_filename), "%s.wal", filename);

  /* Crash recovery: if a WAL exists from a previous crashed session, replay it. */
  int recovered = wal_recover(wal_filename, fd);
  if (recovered > 0) {
    printf("[WAL] Recovered %d page(s) from previous crash.\n", recovered);
    remove(wal_filename);
  }

  /* Re-read file size after potential recovery. */
#ifdef _WIN32
  LARGE_INTEGER recovered_size;
  GetFileSizeEx(fd, &recovered_size);
  file_length = (uint32_t)recovered_size.QuadPart;
#else
  file_length = (uint32_t)lseek(fd, 0, SEEK_END);
#endif

  Pager* pager = malloc(sizeof(Pager));
  pager->file_handle = fd;
  pager->file_length = file_length;
  pager->num_pages = (pager->file_length / PAGE_SIZE);
  strncpy(pager->wal_filename, wal_filename, sizeof(pager->wal_filename) - 1);
  pager->wal_filename[sizeof(pager->wal_filename) - 1] = '\0';

  /* Build log filename: "<db>.log" */
  char log_filename[260];
  snprintf(log_filename, sizeof(log_filename), "%s.log", filename);
  strncpy(pager->log_filename, log_filename, sizeof(pager->log_filename) - 1);
  pager->log_filename[sizeof(pager->log_filename) - 1] = '\0';

  if (pager->file_length % PAGE_SIZE != 0) {
    printf("Db file is not a whole number of pages. Corrupt file.\n");
    exit(EXIT_FAILURE);
  }

  pager->txn.active = false;
  pager->txn.saved_num_pages = 0;
  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    pager->txn.snapshots[i] = NULL;
    pager->txn.had_page[i] = false;
  }

  /* LRU cache init */
  pager->cache_count   = 0;
  pager->lru_head      = LRU_NONE;
  pager->lru_tail      = LRU_NONE;
  pager->stat_hits     = 0;
  pager->stat_misses   = 0;
  pager->stat_evictions = 0;
  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    pager->pages[i]     = NULL;
    pager->lru_prev[i]  = LRU_NONE;
    pager->lru_next[i]  = LRU_NONE;
    pager->pin_count[i] = 0;
  }

  return pager;
}

Table* db_open(const char* filename) {
  Pager* pager = pager_open(filename);

  if (g_stats.start_time == 0) g_stats.start_time = time(NULL);

  Table* table = malloc(sizeof(Table));
  table->pager = pager;
  table->root_page_num = 0;

  if (pager->num_pages == 0) {
    void* root_node = get_page(pager, 0);
    initialize_leaf_node(root_node);
    set_node_root(root_node, true);
  }

  return table;
}

InputBuffer* new_input_buffer() {
  InputBuffer* input_buffer = malloc(sizeof(InputBuffer));
  input_buffer->buffer = NULL;
  input_buffer->buffer_length = 0;
  input_buffer->input_length = 0;
  return input_buffer;
}

void print_prompt() { printf("db > "); }

#define INPUT_BUF_SIZE 1024

void read_input(InputBuffer* input_buffer) {
  if (input_buffer->buffer == NULL) {
    input_buffer->buffer = malloc(INPUT_BUF_SIZE);
    input_buffer->buffer_length = INPUT_BUF_SIZE;
  }

  if (fgets(input_buffer->buffer, (int)input_buffer->buffer_length, stdin) == NULL) {
    printf("Error reading input\n");
    exit(EXIT_FAILURE);
  }

  size_t len = strlen(input_buffer->buffer);
  if (len > 0 && input_buffer->buffer[len - 1] == '\n') {
    input_buffer->buffer[len - 1] = 0;
    len -= 1;
  }
  input_buffer->input_length = len;
}

void close_input_buffer(InputBuffer* input_buffer) {
    free(input_buffer->buffer);
    free(input_buffer);
}

void db_close(Table* table) {
  Pager* pager = table->pager;

  /* Auto-rollback any uncommitted transaction so the db file only ever
     contains fully committed data. */
  if (pager->txn.active) {
    printf("[TXN] Warning: uncommitted transaction discarded on exit.\n");
    txn_rollback_silent(pager);
  }

  /* WAL checkpoint: write pages to WAL, then to db, then delete WAL.
     If we crash between writing the WAL and writing the db, the WAL
     will be replayed on the next startup (crash recovery). */
  wal_checkpoint(pager);

  for (uint32_t i = 0; i < pager->num_pages; i++) {
    free(pager->pages[i]);
    pager->pages[i] = NULL;
  }

#ifdef _WIN32
  CloseHandle(pager->file_handle);
#else
  close(pager->file_handle);
#endif
  free(pager);
  free(table);
}

MetaCommandResult do_meta_command(InputBuffer* input_buffer, Table *table) {
  if (strcmp(input_buffer->buffer, ".exit") == 0) {
    return META_COMMAND_SUCCESS;  /* caller handles db_close and exit */
  } else if (strcmp(input_buffer->buffer, ".btree") == 0) {
    db_output("Tree:\n");
    print_tree(table->pager, 0, 0);
    return META_COMMAND_SUCCESS;
  } else if (strcmp(input_buffer->buffer, ".constants") == 0) {
    printf("Constants:\n");
    print_constants();
    return META_COMMAND_SUCCESS;
  } else if (strcmp(input_buffer->buffer, ".log") == 0) {
    FILE* f = fopen(table->pager->log_filename, "r");
    if (!f) {
      db_output("No query log yet.\n");
      return META_COMMAND_SUCCESS;
    }
    /* Collect all lines, print the last 20. */
    #define LOG_TAIL 20
    char lines[LOG_TAIL][256];
    int count = 0, idx = 0;
    while (fgets(lines[idx], sizeof(lines[idx]), f)) {
      idx = (idx + 1) % LOG_TAIL;
      count++;
    }
    fclose(f);
    int start = count < LOG_TAIL ? 0 : idx;
    int n = count < LOG_TAIL ? count : LOG_TAIL;
    db_output("Last %d queries:\n", n);
    for (int i = 0; i < n; i++) {
      db_output("  %s", lines[(start + i) % LOG_TAIL]);
    }
    return META_COMMAND_SUCCESS;
  } else if (strcmp(input_buffer->buffer, ".cache") == 0) {
    db_output("Cache stats:\n");
    db_output("  size:      %d pages\n", CACHE_SIZE);
    db_output("  in use:    %u pages\n", table->pager->cache_count);
    db_output("  hits:      %llu\n", (unsigned long long)table->pager->stat_hits);
    db_output("  misses:    %llu\n", (unsigned long long)table->pager->stat_misses);
    db_output("  evictions: %llu\n", (unsigned long long)table->pager->stat_evictions);
    return META_COMMAND_SUCCESS;
  } else {
    return META_COMMAND_UNRECOGNIZED_COMMAND;
  }
}

PrepareResult prepare_insert(InputBuffer* input_buffer, Statement* statement) {
  statement->type = STATEMENT_INSERT;

  char* input_copy = strdup(input_buffer->buffer);
  strtok(input_copy, " ");
  char* id_string = strtok(NULL, " ");
  char* username = strtok(NULL, " ");
  char* email = strtok(NULL, " ");

  if (id_string == NULL || username == NULL || email == NULL) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }

  char* endptr;
  long id = strtol(id_string, &endptr, 10);
  if (*endptr != '\0' || id < 0 || id > UINT32_MAX) {
    free(input_copy);
    return id < 0 ? PREPARE_NEGATIVE_ID : PREPARE_SYNTAX_ERROR;
  }
  if (strlen(username) > COLUMN_USERNAME_SIZE) {
    free(input_copy);
    return PREPARE_STRING_TOO_LONG;
  }
  if (strlen(email) > COLUMN_EMAIL_SIZE) {
    free(input_copy);
    return PREPARE_STRING_TOO_LONG;
  }

  statement->row_to_insert.id = (uint32_t)id;
  strncpy(statement->row_to_insert.username, username, COLUMN_USERNAME_SIZE);
  statement->row_to_insert.username[COLUMN_USERNAME_SIZE] = '\0';
  strncpy(statement->row_to_insert.email, email, COLUMN_EMAIL_SIZE);
  statement->row_to_insert.email[COLUMN_EMAIL_SIZE] = '\0';

  free(input_copy);
  return PREPARE_SUCCESS;
}

/* Parse "where id <op> <value>" from tokens already advanced past the keyword.
   Returns false and leaves clause unchanged on parse failure. */
static bool parse_where(WhereClause* clause) {
  char* col = strtok(NULL, " ");
  char* op_str = strtok(NULL, " ");
  char* val_str = strtok(NULL, " ");

  if (col == NULL || op_str == NULL || val_str == NULL) return false;
  if (strcmp(col, "id") != 0) return false;

  Operator op;
  if      (strcmp(op_str, "=")  == 0) op = OP_EQ;
  else if (strcmp(op_str, ">")  == 0) op = OP_GT;
  else if (strcmp(op_str, "<")  == 0) op = OP_LT;
  else if (strcmp(op_str, ">=") == 0) op = OP_GTE;
  else if (strcmp(op_str, "<=") == 0) op = OP_LTE;
  else return false;

  char* endptr;
  long val = strtol(val_str, &endptr, 10);
  if (*endptr != '\0' || val < 0) return false;

  clause->has_condition = true;
  clause->op = op;
  clause->value = (uint32_t)val;
  return true;
}

/* select [where id <op> <val>] */
static PrepareResult prepare_select(InputBuffer* input_buffer, Statement* statement) {
  statement->type = STATEMENT_SELECT;
  statement->where.has_condition = false;

  char* input_copy = strdup(input_buffer->buffer);
  strtok(input_copy, " ");       /* consume "select" */
  char* next = strtok(NULL, " ");
  if (next != NULL && strcmp(next, "where") == 0) {
    if (!parse_where(&statement->where)) {
      free(input_copy);
      return PREPARE_SYNTAX_ERROR;
    }
  }
  free(input_copy);
  return PREPARE_SUCCESS;
}

/* delete where id <op> <val> */
static PrepareResult prepare_delete(InputBuffer* input_buffer, Statement* statement) {
  statement->type = STATEMENT_DELETE;
  statement->where.has_condition = false;

  char* input_copy = strdup(input_buffer->buffer);
  strtok(input_copy, " ");       /* consume "delete" */
  char* next = strtok(NULL, " ");
  if (next == NULL || strcmp(next, "where") != 0) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }
  if (!parse_where(&statement->where)) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }
  free(input_copy);
  return PREPARE_SUCCESS;
}

/* update set username=<val> [email=<val>] where id <op> <val>
   Fields can appear in either order; at least one must be present. */
static PrepareResult prepare_update(InputBuffer* input_buffer, Statement* statement) {
  statement->type = STATEMENT_UPDATE;
  statement->where.has_condition = false;
  statement->update_username = false;
  statement->update_email = false;

  char* input_copy = strdup(input_buffer->buffer);
  strtok(input_copy, " ");       /* consume "update" */

  char* next = strtok(NULL, " ");
  if (next == NULL || strcmp(next, "set") != 0) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }

  /* Parse key=value assignments until we hit "where" */
  while ((next = strtok(NULL, " ")) != NULL) {
    if (strcmp(next, "where") == 0) {
      if (!parse_where(&statement->where)) {
        free(input_copy);
        return PREPARE_SYNTAX_ERROR;
      }
      break;
    }

    char* eq = strchr(next, '=');
    if (eq == NULL) { free(input_copy); return PREPARE_SYNTAX_ERROR; }
    *eq = '\0';
    char* field = next;
    char* value = eq + 1;

    if (strcmp(field, "username") == 0) {
      if (strlen(value) > COLUMN_USERNAME_SIZE) { free(input_copy); return PREPARE_STRING_TOO_LONG; }
      strncpy(statement->new_username, value, COLUMN_USERNAME_SIZE);
      statement->new_username[COLUMN_USERNAME_SIZE] = '\0';
      statement->update_username = true;
    } else if (strcmp(field, "email") == 0) {
      if (strlen(value) > COLUMN_EMAIL_SIZE) { free(input_copy); return PREPARE_STRING_TOO_LONG; }
      strncpy(statement->new_email, value, COLUMN_EMAIL_SIZE);
      statement->new_email[COLUMN_EMAIL_SIZE] = '\0';
      statement->update_email = true;
    } else {
      free(input_copy);
      return PREPARE_SYNTAX_ERROR;
    }
  }

  if (!statement->update_username && !statement->update_email) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }
  if (!statement->where.has_condition) {
    free(input_copy);
    return PREPARE_SYNTAX_ERROR;
  }

  free(input_copy);
  return PREPARE_SUCCESS;
}

PrepareResult prepare_statement(InputBuffer* input_buffer,
                                Statement* statement) {
  if (strncmp(input_buffer->buffer, "insert", 6) == 0) {
    return prepare_insert(input_buffer, statement);
  }
  if (strncmp(input_buffer->buffer, "select", 6) == 0) {
    return prepare_select(input_buffer, statement);
  }
  if (strncmp(input_buffer->buffer, "delete", 6) == 0) {
    return prepare_delete(input_buffer, statement);
  }
  if (strncmp(input_buffer->buffer, "update", 6) == 0) {
    return prepare_update(input_buffer, statement);
  }
  if (strcmp(input_buffer->buffer, "begin") == 0) {
    statement->type = STATEMENT_BEGIN;   return PREPARE_SUCCESS;
  }
  if (strcmp(input_buffer->buffer, "commit") == 0) {
    statement->type = STATEMENT_COMMIT;  return PREPARE_SUCCESS;
  }
  if (strcmp(input_buffer->buffer, "rollback") == 0) {
    statement->type = STATEMENT_ROLLBACK; return PREPARE_SUCCESS;
  }
  if (strcmp(input_buffer->buffer, "stats") == 0) {
    statement->type = STATEMENT_STATS; return PREPARE_SUCCESS;
  }

  return PREPARE_UNRECOGNIZED_STATEMENT;
}

void leaf_node_insert(Cursor* cursor, uint32_t key, Row* value) {
  void* node = get_page(cursor->table->pager, cursor->page_num);

  uint32_t num_cells = *leaf_node_num_cells(node);
  if (num_cells >= LEAF_NODE_MAX_CELLS) {
    leaf_node_split_and_insert(cursor, key, value);
    return;
  }

  if (cursor->cell_num < num_cells) {
    for (uint32_t i = num_cells; i > cursor->cell_num; i--) {
      memcpy(leaf_node_cell(node, i), leaf_node_cell(node, i - 1),
             LEAF_NODE_CELL_SIZE);
    }
  }

  *(leaf_node_num_cells(node)) += 1;
  *(leaf_node_key(node, cursor->cell_num)) = key;
  serialize_row(value, leaf_node_value(node, cursor->cell_num));
}

ExecuteResult execute_insert(Statement* statement, Table* table) {
  void* node = get_page(table->pager, table->root_page_num);
  uint32_t num_cells = (*leaf_node_num_cells(node));

  Row* row_to_insert = &(statement->row_to_insert);
  uint32_t key_to_insert = row_to_insert->id;
  Cursor* cursor = table_find(table, key_to_insert);

  if (cursor->cell_num < num_cells) {
    uint32_t key_at_index = *leaf_node_key(node, cursor->cell_num);
    if (key_at_index == key_to_insert) {
      free(cursor);
      return EXECUTE_DUPLICATE_KEY;
    }
  }

  leaf_node_insert(cursor, row_to_insert->id, row_to_insert);
  free(cursor);
  statement->rows_affected = 1;
  return EXECUTE_SUCCESS;
}

/* Returns true if a row with the given id satisfies the WHERE clause. */
static bool row_matches(uint32_t id, const WhereClause* w) {
  if (!w->has_condition) return true;
  switch (w->op) {
    case OP_EQ:  return id == w->value;
    case OP_GT:  return id >  w->value;
    case OP_LT:  return id <  w->value;
    case OP_GTE: return id >= w->value;
    case OP_LTE: return id <= w->value;
  }
  return false;
}

/* Remove the cell at cursor->cell_num by shifting later cells left. */
static void leaf_node_delete(Cursor* cursor) {
  void* node = get_page(cursor->table->pager, cursor->page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);

  for (uint32_t i = cursor->cell_num; i < num_cells - 1; i++) {
    memcpy(leaf_node_cell(node, i), leaf_node_cell(node, i + 1), LEAF_NODE_CELL_SIZE);
  }
  (*leaf_node_num_cells(node))--;
}

ExecuteResult execute_select(Statement* statement, Table* table) {
  const WhereClause* w = &statement->where;
  Cursor* cursor;

  /* For equality on the indexed key, jump straight to it. */
  if (w->has_condition && w->op == OP_EQ) {
    cursor = table_find(table, w->value);
  } else {
    cursor = table_start(table);
  }

  Row row;
  while (!cursor->end_of_table) {
    deserialize_row(cursor_value(cursor), &row);
    if (row_matches(row.id, w)) {
      print_row(&row);
    }
    /* Early exit: if scanning forward past an upper bound, stop. */
    if (w->has_condition && (w->op == OP_LT || w->op == OP_LTE) && row.id >= w->value) {
      break;
    }
    cursor_advance(cursor);
  }

  free(cursor);
  return EXECUTE_SUCCESS;
}

ExecuteResult execute_delete(Statement* statement, Table* table) {
  const WhereClause* w = &statement->where;
  uint32_t deleted = 0;

  Cursor* cursor = w->has_condition && w->op == OP_EQ
    ? table_find(table, w->value)
    : table_start(table);

  while (!cursor->end_of_table) {
    Row row;
    deserialize_row(cursor_value(cursor), &row);

    if (row_matches(row.id, w)) {
      leaf_node_delete(cursor);
      deleted++;
      /* Don't advance: the next cell slid into cursor->cell_num. */
      /* Re-check bounds. */
      void* node = get_page(cursor->table->pager, cursor->page_num);
      if (cursor->cell_num >= *leaf_node_num_cells(node)) {
        uint32_t next_page = *leaf_node_next_leaf(node);
        if (next_page == 0) { cursor->end_of_table = true; }
        else { cursor->page_num = next_page; cursor->cell_num = 0; }
      }
    } else {
      cursor_advance(cursor);
    }
  }

  free(cursor);
  statement->rows_affected = deleted;
  db_output("%d row(s) deleted.\n", deleted);
  return EXECUTE_SUCCESS_SILENT;
}

ExecuteResult execute_update(Statement* statement, Table* table) {
  const WhereClause* w = &statement->where;
  uint32_t updated = 0;

  Cursor* cursor = w->has_condition && w->op == OP_EQ
    ? table_find(table, w->value)
    : table_start(table);

  while (!cursor->end_of_table) {
    Row row;
    deserialize_row(cursor_value(cursor), &row);

    if (row_matches(row.id, w)) {
      if (statement->update_username)
        strncpy(row.username, statement->new_username, COLUMN_USERNAME_SIZE + 1);
      if (statement->update_email)
        strncpy(row.email, statement->new_email, COLUMN_EMAIL_SIZE + 1);
      serialize_row(&row, cursor_value(cursor));
      updated++;
    }
    cursor_advance(cursor);
  }

  free(cursor);
  statement->rows_affected = updated;
  db_output("%d row(s) updated.\n", updated);
  return EXECUTE_SUCCESS_SILENT;
}

/* Release all pins after a command finishes so the LRU can evict freely. */
static void unpin_all(Pager* pager) {
  memset(pager->pin_count, 0, sizeof(pager->pin_count));
}

/* Append one line to the query log file. */
static void query_log(Pager* pager, const char* query, const char* result, double ms) {
  FILE* f = fopen(pager->log_filename, "a");
  if (!f) return;
  time_t now = time(NULL);
  struct tm* t = localtime(&now);
  char ts[32];
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", t);
  fprintf(f, "[%s] %-40s | %-16s | %.2f ms\n", ts, query, result, ms);
  fclose(f);
}

static void execute_stats(Table* table) {
  Pager* p = table->pager;
  time_t uptime = time(NULL) - g_stats.start_time;
  uint64_t total_accesses = p->stat_hits + p->stat_misses;
  double hit_rate = total_accesses > 0
    ? (double)p->stat_hits / (double)total_accesses * 100.0
    : 0.0;

  db_output("=== Database Stats ===\n");
  db_output("Uptime:         %lld s\n",    (long long)uptime);
  db_output("Total queries:  %llu\n",      (unsigned long long)g_stats.total_queries);
  db_output("Rows inserted:  %llu\n",      (unsigned long long)g_stats.rows_inserted);
  db_output("Rows deleted:   %llu\n",      (unsigned long long)g_stats.rows_deleted);
  db_output("Rows updated:   %llu\n",      (unsigned long long)g_stats.rows_updated);
  db_output("Cache size:     %d pages\n",  CACHE_SIZE);
  db_output("Cache in use:   %u pages\n",  p->cache_count);
  db_output("Cache hits:     %llu\n",      (unsigned long long)p->stat_hits);
  db_output("Cache misses:   %llu\n",      (unsigned long long)p->stat_misses);
  db_output("Cache hit rate: %.1f%%\n",    hit_rate);
  db_output("Evictions:      %llu\n",      (unsigned long long)p->stat_evictions);
}

ExecuteResult execute_statement(Statement* statement, Table *table) {
  switch (statement->type) {
    case STATEMENT_INSERT:   return execute_insert(statement, table);
    case STATEMENT_SELECT:   return execute_select(statement, table);
    case STATEMENT_DELETE:   return execute_delete(statement, table);
    case STATEMENT_UPDATE:   return execute_update(statement, table);
    case STATEMENT_BEGIN:    txn_begin(table->pager);    return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_COMMIT:   txn_commit(table->pager);   return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_ROLLBACK: txn_rollback(table->pager); return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_STATS:    execute_stats(table);       return EXECUTE_SUCCESS_SILENT;
  }
  return EXECUTE_SUCCESS;
}

/* ============================================================
 * process_command — shared core used by REPL, server, and tests.
 *
 * Runs one command string against the table. All output goes
 * through db_output() so it can be captured for network clients.
 *
 * Returns true if the caller should exit (.exit was received).
 * ============================================================ */
static bool process_command(Table* table, const char* cmd) {
  InputBuffer buf;
  buf.buffer        = (char*)cmd;
  buf.buffer_length = strlen(cmd) + 1;
  buf.input_length  = strlen(cmd);

  if (buf.buffer[0] == '.') {
    switch (do_meta_command(&buf, table)) {
      case META_COMMAND_SUCCESS:
        unpin_all(table->pager);
        return strcmp(cmd, ".exit") == 0;
      case META_COMMAND_UNRECOGNIZED_COMMAND:
        db_output("Unrecognized command '%s'\n", cmd);
        unpin_all(table->pager);
        return false;
    }
  }

  Statement statement;
  switch (prepare_statement(&buf, &statement)) {
    case PREPARE_SUCCESS:             break;
    case PREPARE_NEGATIVE_ID:         db_output("ID must be positive.\n");                       return false;
    case PREPARE_STRING_TOO_LONG:     db_output("String is too long.\n");                        return false;
    case PREPARE_SYNTAX_ERROR:        db_output("Syntax error. Could not parse statement.\n");   return false;
    case PREPARE_UNRECOGNIZED_STATEMENT:
      db_output("Unrecognized keyword at start of '%s'.\n", cmd);
      return false;
  }

  clock_t t0 = clock();
  ExecuteResult res = execute_statement(&statement, table);
  double elapsed_ms = (double)(clock() - t0) / CLOCKS_PER_SEC * 1000.0;

  const char* result_str = "ok";
  switch (res) {
    case EXECUTE_SUCCESS:
      db_output("Executed.\n");
      break;
    case EXECUTE_SUCCESS_SILENT:
      break;
    case EXECUTE_DUPLICATE_KEY:
      db_output("Error: Duplicate key.\n");
      result_str = "duplicate key";
      break;
    case EXECUTE_TABLE_FULL:
      db_output("Error: Table full.\n");
      result_str = "table full";
      break;
  }

  /* Update global stats counters. */
  g_stats.total_queries++;
  if (res == EXECUTE_SUCCESS || res == EXECUTE_SUCCESS_SILENT) {
    if (statement.type == STATEMENT_INSERT) g_stats.rows_inserted += statement.rows_affected;
    if (statement.type == STATEMENT_DELETE) g_stats.rows_deleted  += statement.rows_affected;
    if (statement.type == STATEMENT_UPDATE) g_stats.rows_updated  += statement.rows_affected;
  }

  query_log(table->pager, cmd, result_str, elapsed_ms);
  unpin_all(table->pager);
  return false;
}

/* ============================================================
 * Network helpers — cross-platform send/recv of length-prefixed
 * messages.  Wire format: [uint32_t len (big-endian)][bytes]
 * ============================================================ */

static bool net_send_all(sock_t s, const char* buf, int len) {
  int sent = 0;
  while (sent < len) {
    int n = send(s, buf + sent, len - sent, 0);
    if (n <= 0) return false;
    sent += n;
  }
  return true;
}

static bool net_recv_all(sock_t s, char* buf, int len) {
  int got = 0;
  while (got < len) {
    int n = recv(s, buf + got, len - got, 0);
    if (n <= 0) return false;
    got += n;
  }
  return true;
}

static bool net_send_msg(sock_t s, const char* data, uint32_t len) {
  uint32_t net_len = htonl(len);
  if (!net_send_all(s, (char*)&net_len, 4)) return false;
  return net_send_all(s, data, (int)len);
}

/* Caller must free() the returned buffer. Returns NULL on disconnect. */
static char* net_recv_msg(sock_t s, uint32_t* out_len) {
  uint32_t net_len;
  if (!net_recv_all(s, (char*)&net_len, 4)) return NULL;
  uint32_t len = ntohl(net_len);
  if (len == 0 || len > OUTPUT_BUF_SIZE) return NULL;
  char* buf = malloc(len + 1);
  if (!net_recv_all(s, buf, (int)len)) { free(buf); return NULL; }
  buf[len] = '\0';
  if (out_len) *out_len = len;
  return buf;
}

/* ============================================================
 * Server mode — one thread per client, serialized via g_db_lock.
 * ============================================================ */

typedef struct {
  Table*           table;
  sock_t           client;
  struct sockaddr_in addr;
} ClientArgs;

/* Per-client thread: runs until the client disconnects or sends .exit. */
#ifdef _WIN32
static DWORD WINAPI handle_client(LPVOID arg) {
#else
static void* handle_client(void* arg) {
#endif
  ClientArgs* ca = (ClientArgs*)arg;
  Table*  table  = ca->table;
  sock_t  client = ca->client;
  printf("[server] Client connected from %s\n", inet_ntoa(ca->addr.sin_addr));
  free(ca);

  while (true) {
    char* cmd = net_recv_msg(client, NULL);
    if (!cmd) break;

    mutex_lock(&g_db_lock);
    g_out_len = 0;
    g_capture = true;
    bool should_exit = process_command(table, cmd);
    g_capture = false;
    char  response[OUTPUT_BUF_SIZE];
    uint32_t resp_len = (uint32_t)g_out_len;
    memcpy(response, g_out_buf, resp_len);
    mutex_unlock(&g_db_lock);

    free(cmd);
    net_send_msg(client, response, resp_len);

    if (should_exit) {
      sock_close(client);
      /* .exit from any client shuts the whole server down. */
      mutex_lock(&g_db_lock);
      db_close(table);
      mutex_unlock(&g_db_lock);
      mutex_destroy(&g_db_lock);
#ifdef _WIN32
      WSACleanup();
      ExitProcess(0);
#else
      exit(EXIT_SUCCESS);
#endif
    }
  }

  sock_close(client);
  printf("[server] Client disconnected.\n");
#ifdef _WIN32
  return 0;
#else
  return NULL;
#endif
}

static void run_server(uint16_t port, const char* db_filename) {
#ifdef _WIN32
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2,2), &wsa) != 0) {
    printf("WSAStartup failed\n"); exit(EXIT_FAILURE);
  }
#endif

  mutex_init(&g_db_lock);

  sock_t server = socket(AF_INET, SOCK_STREAM, 0);
  if (server == SOCK_INVALID) { printf("socket() failed\n"); exit(EXIT_FAILURE); }

  int opt = 1;
  setsockopt(server, SOL_SOCKET, SO_REUSEADDR, (char*)&opt, sizeof(opt));

  struct sockaddr_in addr = {0};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port        = htons(port);

  if (bind(server, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    printf("bind() failed on port %u\n", port); exit(EXIT_FAILURE);
  }
  if (listen(server, 5) < 0) {
    printf("listen() failed\n"); exit(EXIT_FAILURE);
  }

  Table* table = db_open(db_filename);
  printf("[server] Listening on port %u  (db: %s)\n", port, db_filename);
  printf("[server] Ctrl-C to stop.\n");

  while (true) {
    struct sockaddr_in client_addr;
#ifdef _WIN32
    int addr_len = sizeof(client_addr);
#else
    socklen_t addr_len = sizeof(client_addr);
#endif
    sock_t client = accept(server, (struct sockaddr*)&client_addr, &addr_len);
    if (client == SOCK_INVALID) continue;

    ClientArgs* ca = malloc(sizeof(ClientArgs));
    ca->table  = table;
    ca->client = client;
    ca->addr   = client_addr;

#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 0, handle_client, ca, 0, NULL);
    if (t) CloseHandle(t);  /* detach */
#else
    db_thread_t t;
    pthread_create(&t, NULL, handle_client, ca);
    pthread_detach(t);
#endif
  }

  db_close(table);
  sock_close(server);
  mutex_destroy(&g_db_lock);
#ifdef _WIN32
  WSACleanup();
#endif
}

/* ============================================================
 * Client mode
 * ============================================================ */
static void run_client(const char* host, uint16_t port) {
#ifdef _WIN32
  WSADATA wsa;
  WSAStartup(MAKEWORD(2,2), &wsa);
#endif

  sock_t s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == SOCK_INVALID) { printf("socket() failed\n"); exit(EXIT_FAILURE); }

  struct hostent* he = gethostbyname(host);
  if (!he) { printf("Cannot resolve host '%s'\n", host); exit(EXIT_FAILURE); }

  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_port   = htons(port);
  memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);

  if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
    printf("Cannot connect to %s:%u\n", host, port); exit(EXIT_FAILURE);
  }
  printf("Connected to %s:%u\n", host, port);

  char line[INPUT_BUF_SIZE];
  while (true) {
    printf("db > ");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) break;

    size_t len = strlen(line);
    if (len > 0 && line[len-1] == '\n') line[--len] = '\0';
    if (len == 0) continue;

    if (!net_send_msg(s, line, (uint32_t)len)) break;

    char* response = net_recv_msg(s, NULL);
    if (!response) break;
    fputs(response, stdout);
    bool done = strcmp(line, ".exit") == 0;
    free(response);
    if (done) break;
  }

  sock_close(s);
#ifdef _WIN32
  WSACleanup();
#endif
}

/* ============================================================
 * main
 * ============================================================ */
int main(int argc, char* argv[]) {
  /* --server PORT DBFILE */
  if (argc == 4 && strcmp(argv[1], "--server") == 0) {
    uint16_t port = (uint16_t)atoi(argv[2]);
    run_server(port, argv[3]);
    return 0;
  }

  /* --client HOST PORT */
  if (argc == 4 && strcmp(argv[1], "--client") == 0) {
    uint16_t port = (uint16_t)atoi(argv[3]);
    run_client(argv[2], port);
    return 0;
  }

  /* Embedded REPL: ./database mydb.db */
  if (argc < 2) {
    printf("Usage:\n");
    printf("  %s <dbfile>                    -- embedded REPL\n", argv[0]);
    printf("  %s --server <port> <dbfile>    -- TCP server\n", argv[0]);
    printf("  %s --client <host> <port>      -- TCP client\n", argv[0]);
    exit(EXIT_FAILURE);
  }

  mutex_init(&g_db_lock);
  Table* table = db_open(argv[1]);
  InputBuffer* input_buffer = new_input_buffer();
  while (true) {
    print_prompt();
    read_input(input_buffer);
    if (process_command(table, input_buffer->buffer)) {
      close_input_buffer(input_buffer);
      db_close(table);
      break;
    }
  }
  mutex_destroy(&g_db_lock);
  return 0;
}