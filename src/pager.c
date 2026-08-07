#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "pager.h"
#include "btree.h"   /* initialize_leaf_node, set_node_root */

/* ============================================================
 * WAL — Write-Ahead Log
 *
 * File format:
 *   [magic: 8 bytes "WALDB001"]
 *   [page_num: 4][page_data: PAGE_SIZE][checksum: 4]  ... repeated
 *
 * Checksum: sum of page_num + every byte in page_data.
 * Recovery replays records up to the first checksum failure.
 * ============================================================ */

#define WAL_MAGIC     "WALDB001"
#define WAL_MAGIC_LEN 8

static uint32_t wal_checksum(uint32_t page_num, const void* data) {
  uint32_t sum = page_num;
  const uint8_t* b = (const uint8_t*)data;
  for (size_t i = 0; i < PAGE_SIZE; i++) sum += b[i];
  return sum;
}

static void wal_append(FILE* wal, uint32_t page_num, const void* page_data) {
  uint32_t checksum = wal_checksum(page_num, page_data);
  fwrite(&page_num,  sizeof(uint32_t), 1, wal);
  fwrite(page_data,  PAGE_SIZE,        1, wal);
  fwrite(&checksum,  sizeof(uint32_t), 1, wal);
  fflush(wal);
}

void db_write_page(db_file_t db_fd, uint32_t page_num, const void* page_data) {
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
      printf("[WAL] Recovery: checksum mismatch at page %u — stopping.\n", page_num);
      break;
    }
    db_write_page(db_fd, page_num, page_data);
    recovered++;
  }

  fclose(wal);
  return recovered;
}

void wal_checkpoint(Pager* pager) {
  FILE* wal = fopen(pager->wal_filename, "wb");
  if (!wal) {
    printf("Could not create WAL file — aborting to protect data.\n");
    exit(EXIT_FAILURE);
  }
  fwrite(WAL_MAGIC, 1, WAL_MAGIC_LEN, wal);
  for (uint32_t i = 0; i < pager->num_pages; i++) {
    if (pager->pages[i]) wal_append(wal, i, pager->pages[i]);
  }
  fflush(wal);
  fclose(wal);

  for (uint32_t i = 0; i < pager->num_pages; i++) {
    if (pager->pages[i]) db_write_page(pager->file_handle, i, pager->pages[i]);
  }

  remove(pager->wal_filename);
}

/* ============================================================
 * Transactions
 * ============================================================ */

void txn_begin(Pager* pager) {
  if (pager->txn.active) {
    db_output("Error: already in a transaction. COMMIT or ROLLBACK first.\n");
    return;
  }
  pager->txn.active = true;
  pager->txn.saved_num_pages = pager->num_pages;
  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->pages[i]) {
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
    free(pager->txn.snapshots[i]);
    pager->txn.snapshots[i] = NULL;
    pager->txn.had_page[i] = false;
  }
}

static void txn_restore(Pager* pager) {
  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    if (pager->txn.had_page[i]) {
      if (!pager->pages[i]) pager->pages[i] = malloc(PAGE_SIZE);
      memcpy(pager->pages[i], pager->txn.snapshots[i], PAGE_SIZE);
    } else {
      free(pager->pages[i]);
      pager->pages[i] = NULL;
    }
  }
  pager->num_pages = pager->txn.saved_num_pages;
}

void txn_rollback(Pager* pager) {
  if (!pager->txn.active) { db_output("Error: no active transaction.\n"); return; }
  txn_restore(pager);
  txn_free_snapshots(pager);
  pager->txn.active = false;
  db_output("Rolled back.\n");
}

void txn_rollback_silent(Pager* pager) {
  if (!pager->txn.active) return;
  txn_restore(pager);
  txn_free_snapshots(pager);
  pager->txn.active = false;
}

void txn_commit(Pager* pager) {
  if (!pager->txn.active) { db_output("Error: no active transaction.\n"); return; }
  txn_free_snapshots(pager);
  pager->txn.active = false;
  wal_checkpoint(pager);
  db_output("Committed.\n");
}

/* ============================================================
 * LRU page cache
 *
 * Doubly-linked list ordered by recency:
 *   lru_head → [most recent] ↔ … ↔ [least recent] ← lru_tail
 *
 * get_page:   hit  → touch (move to head), pin, return pointer.
 *             miss → evict LRU if full, load from disk, push head.
 * Eviction:   write page to disk, free memory, remove from list.
 *             Skips pinned pages and pages in active transactions.
 * unpin_all:  call after each command to allow future eviction.
 * ============================================================ */

static void lru_remove(Pager* pager, uint32_t pn) {
  int32_t prev = pager->lru_prev[pn];
  int32_t next = pager->lru_next[pn];
  if (prev != LRU_NONE) pager->lru_next[prev] = next; else pager->lru_head = next;
  if (next != LRU_NONE) pager->lru_prev[next] = prev; else pager->lru_tail = prev;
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

/* Walk from LRU tail toward head; evict first unpinned page found. */
static void lru_evict_one(Pager* pager) {
  int32_t cur = pager->lru_tail;
  while (cur != LRU_NONE) {
    uint32_t candidate = (uint32_t)cur;
    if (pager->pin_count[candidate] == 0) {
      if (pager->pages[candidate]) {
        db_write_page(pager->file_handle, candidate, pager->pages[candidate]);
        free(pager->pages[candidate]);
        pager->pages[candidate] = NULL;
      }
      lru_remove(pager, candidate);
      pager->cache_count--;
      pager->stat_evictions++;
      return;
    }
    cur = pager->lru_prev[cur];
  }
  /* All cached pages pinned — cache grows beyond CACHE_SIZE for this command. */
}

void* get_page(Pager* pager, uint32_t page_num) {
  if (page_num > TABLE_MAX_PAGES) {
    printf("Tried to fetch page number out of bounds. %d > %d\n",
           page_num, TABLE_MAX_PAGES);
    exit(EXIT_FAILURE);
  }

  if (pager->pages[page_num]) {
    pager->stat_hits++;
    lru_touch(pager, page_num);
    pager->pin_count[page_num]++;
    return pager->pages[page_num];
  }

  pager->stat_misses++;
  if (pager->cache_count >= CACHE_SIZE && !pager->txn.active)
    lru_evict_one(pager);

  void* page = malloc(PAGE_SIZE);

  /* Use pager->num_pages (not file_length) so pages written by eviction
     are correctly reloaded rather than returned as uninitialised memory. */
  if (page_num < pager->num_pages) {
#ifdef _WIN32
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)page_num * PAGE_SIZE;
    SetFilePointerEx(pager->file_handle, li, NULL, FILE_BEGIN);
    DWORD bytes_read;
    ReadFile(pager->file_handle, page, PAGE_SIZE, &bytes_read, NULL);
#else
    lseek(pager->file_handle, (off_t)page_num * PAGE_SIZE, SEEK_SET);
    read(pager->file_handle, page, PAGE_SIZE);
#endif
  }

  pager->pages[page_num] = page;
  if (page_num >= pager->num_pages) pager->num_pages = page_num + 1;
  pager->cache_count++;
  pager->pin_count[page_num]++;
  lru_push_head(pager, page_num);
  return pager->pages[page_num];
}

void unpin_all(Pager* pager) {
  memset(pager->pin_count, 0, sizeof(pager->pin_count));
}

/* ============================================================
 * Pager open / Table open & close
 * ============================================================ */

Pager* pager_open(const char* filename) {
#ifdef _WIN32
  db_file_t fd = CreateFileA(filename,
    GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
    NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (fd == DB_INVALID_FILE) { printf("Unable to open file\n"); exit(EXIT_FAILURE); }
  LARGE_INTEGER file_size;
  if (!GetFileSizeEx(fd, &file_size)) { printf("Unable to get file size\n"); exit(EXIT_FAILURE); }
  uint32_t file_length = (uint32_t)file_size.QuadPart;
#else
  db_file_t fd = open(filename, O_RDWR | O_CREAT, S_IRUSR | S_IWUSR);
  if (fd == DB_INVALID_FILE) { printf("Unable to open file\n"); exit(EXIT_FAILURE); }
  off_t file_size = lseek(fd, 0, SEEK_END);
  if (file_size == -1) { printf("Unable to get file size\n"); exit(EXIT_FAILURE); }
  uint32_t file_length = (uint32_t)file_size;
#endif

  char wal_filename[260];
  snprintf(wal_filename, sizeof(wal_filename), "%s.wal", filename);

  int recovered = wal_recover(wal_filename, fd);
  if (recovered > 0) {
    printf("[WAL] Recovered %d page(s) from previous crash.\n", recovered);
    remove(wal_filename);
  }

#ifdef _WIN32
  LARGE_INTEGER recovered_size;
  GetFileSizeEx(fd, &recovered_size);
  file_length = (uint32_t)recovered_size.QuadPart;
#else
  file_length = (uint32_t)lseek(fd, 0, SEEK_END);
#endif

  if (file_length % PAGE_SIZE != 0) {
    printf("Db file is not a whole number of pages. Corrupt file.\n");
    exit(EXIT_FAILURE);
  }

  Pager* pager       = malloc(sizeof(Pager));
  pager->file_handle = fd;
  pager->file_length = file_length;
  pager->num_pages   = file_length / PAGE_SIZE;

  snprintf(pager->wal_filename, sizeof(pager->wal_filename), "%s.wal", filename);
  snprintf(pager->log_filename, sizeof(pager->log_filename), "%s.log", filename);

  pager->txn.active         = false;
  pager->txn.saved_num_pages = 0;

  pager->cache_count    = 0;
  pager->lru_head       = LRU_NONE;
  pager->lru_tail       = LRU_NONE;
  pager->stat_hits      = 0;
  pager->stat_misses    = 0;
  pager->stat_evictions = 0;

  for (uint32_t i = 0; i < TABLE_MAX_PAGES; i++) {
    pager->pages[i]          = NULL;
    pager->lru_prev[i]       = LRU_NONE;
    pager->lru_next[i]       = LRU_NONE;
    pager->pin_count[i]      = 0;
    pager->txn.snapshots[i]  = NULL;
    pager->txn.had_page[i]   = false;
  }

  return pager;
}

Table* db_open(const char* filename) {
  Pager* pager = pager_open(filename);

  if (g_stats.start_time == 0) g_stats.start_time = time(NULL);

  Table* table        = malloc(sizeof(Table));
  table->pager        = pager;
  table->root_page_num = 0;

  if (pager->num_pages == 0) {
    void* root_node = get_page(pager, 0);
    initialize_leaf_node(root_node);
    set_node_root(root_node, true);
    unpin_all(pager);
  }

  return table;
}

void db_close(Table* table) {
  Pager* pager = table->pager;

  if (pager->txn.active) {
    printf("[TXN] Warning: uncommitted transaction discarded on exit.\n");
    txn_rollback_silent(pager);
  }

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
