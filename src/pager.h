#ifndef PAGER_H
#define PAGER_H

/* ============================================================
 * pager.h — page cache, LRU eviction, WAL, and transactions
 * ============================================================ */

#include "types.h"

/* ---- LRU cache ------------------------------------------- */
#define CACHE_SIZE 32   /* max resident pages; pinned pages bypass this limit */
#define LRU_NONE   (-1) /* sentinel: no neighbour in LRU list */

/* ---- Transaction snapshot -------------------------------- */
typedef struct {
  bool     active;
  uint32_t saved_num_pages;
  bool     had_page[TABLE_MAX_PAGES];
  void*    snapshots[TABLE_MAX_PAGES];
} Transaction;

/* ---- Pager ----------------------------------------------- */
typedef struct {
  db_file_t   file_handle;
  uint32_t    file_length;
  uint32_t    num_pages;
  void*       pages[TABLE_MAX_PAGES];
  char        wal_filename[260];
  char        log_filename[260];
  Transaction txn;

  /* LRU doubly-linked list (most-recent → head, least-recent → tail) */
  uint32_t cache_count;
  int32_t  lru_head;
  int32_t  lru_tail;
  int32_t  lru_prev[TABLE_MAX_PAGES];
  int32_t  lru_next[TABLE_MAX_PAGES];

  /* Per-page pin counts — incremented by get_page, zeroed after each command */
  uint32_t pin_count[TABLE_MAX_PAGES];

  /* Cache statistics */
  uint64_t stat_hits;
  uint64_t stat_misses;
  uint64_t stat_evictions;
} Pager;

/* ---- Table & Cursor -------------------------------------- */
typedef struct {
  Pager*   pager;
  uint32_t root_page_num;
} Table;

typedef struct {
  Table*   table;
  uint32_t page_num;
  uint32_t cell_num;
  bool     end_of_table;
} Cursor;

/* ---- Public API ------------------------------------------ */
Pager* pager_open(const char* filename);
void*  get_page(Pager* pager, uint32_t page_num);
void   unpin_all(Pager* pager);

Table* db_open(const char* filename);
void   db_close(Table* table);

/* Transactions */
void txn_begin(Pager* pager);
void txn_commit(Pager* pager);
void txn_rollback(Pager* pager);
void txn_rollback_silent(Pager* pager);

/* WAL checkpoint (also called by sql.c on commit) */
void wal_checkpoint(Pager* pager);

/* Low-level page write used by eviction & checkpoint */
void db_write_page(db_file_t db_fd, uint32_t page_num, const void* page_data);

#endif /* PAGER_H */
