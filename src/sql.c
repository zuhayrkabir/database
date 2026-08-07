#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "sql.h"

/* ============================================================
 * Global state — output capture and stats
 * ============================================================ */

DbStats g_stats = {0};

char   g_out_buf[OUTPUT_BUF_SIZE];
size_t g_out_len = 0;
bool   g_capture = false;

void db_output(const char* fmt, ...) {
  va_list args;
  va_start(args, fmt);
  if (g_capture) {
    g_out_len += (size_t)vsnprintf(g_out_buf + g_out_len,
                                   OUTPUT_BUF_SIZE - g_out_len, fmt, args);
  } else {
    vprintf(fmt, args);
  }
  va_end(args);
}

/* ============================================================
 * InputBuffer helpers
 * ============================================================ */

InputBuffer* new_input_buffer(void) {
  InputBuffer* ib = malloc(sizeof(InputBuffer));
  ib->buffer        = NULL;
  ib->buffer_length = 0;
  ib->input_length  = 0;
  return ib;
}

void close_input_buffer(InputBuffer* ib) { free(ib->buffer); free(ib); }

void print_prompt(void) { printf("db > "); }

void read_input(InputBuffer* ib) {
  if (!ib->buffer) {
    ib->buffer        = malloc(INPUT_BUF_SIZE);
    ib->buffer_length = INPUT_BUF_SIZE;
  }
  if (!fgets(ib->buffer, (int)ib->buffer_length, stdin)) {
    printf("Error reading input\n"); exit(EXIT_FAILURE);
  }
  size_t len = strlen(ib->buffer);
  if (len > 0 && ib->buffer[len - 1] == '\n') ib->buffer[--len] = '\0';
  ib->input_length = len;
}

/* ============================================================
 * SQL parsing
 * ============================================================ */

static bool parse_where(WhereClause* clause) {
  char* col     = strtok(NULL, " ");
  char* op_str  = strtok(NULL, " ");
  char* val_str = strtok(NULL, " ");
  if (!col || !op_str || !val_str || strcmp(col, "id") != 0) return false;

  Operator op;
  if      (!strcmp(op_str, "="))  op = OP_EQ;
  else if (!strcmp(op_str, ">"))  op = OP_GT;
  else if (!strcmp(op_str, "<"))  op = OP_LT;
  else if (!strcmp(op_str, ">=")) op = OP_GTE;
  else if (!strcmp(op_str, "<=")) op = OP_LTE;
  else return false;

  char* endptr;
  long val = strtol(val_str, &endptr, 10);
  if (*endptr || val < 0) return false;

  clause->has_condition = true;
  clause->op    = op;
  clause->value = (uint32_t)val;
  return true;
}

static PrepareResult prepare_insert(InputBuffer* ib, Statement* stmt) {
  stmt->type = STATEMENT_INSERT;
  char* copy = strdup(ib->buffer);
  strtok(copy, " ");
  char* id_s  = strtok(NULL, " ");
  char* user  = strtok(NULL, " ");
  char* email = strtok(NULL, " ");

  if (!id_s || !user || !email) { free(copy); return PREPARE_SYNTAX_ERROR; }

  char* endptr;
  long id = strtol(id_s, &endptr, 10);
  if (*endptr || id < 0 || (unsigned long)id > UINT32_MAX) { free(copy); return id < 0 ? PREPARE_NEGATIVE_ID : PREPARE_SYNTAX_ERROR; }
  if (strlen(user)  > COLUMN_USERNAME_SIZE) { free(copy); return PREPARE_STRING_TOO_LONG; }
  if (strlen(email) > COLUMN_EMAIL_SIZE)    { free(copy); return PREPARE_STRING_TOO_LONG; }

  stmt->row_to_insert.id = (uint32_t)id;
  strncpy(stmt->row_to_insert.username, user,  COLUMN_USERNAME_SIZE);
  stmt->row_to_insert.username[COLUMN_USERNAME_SIZE] = '\0';
  strncpy(stmt->row_to_insert.email,    email, COLUMN_EMAIL_SIZE);
  stmt->row_to_insert.email[COLUMN_EMAIL_SIZE] = '\0';

  free(copy);
  return PREPARE_SUCCESS;
}

static PrepareResult prepare_select(InputBuffer* ib, Statement* stmt) {
  stmt->type = STATEMENT_SELECT;
  stmt->where.has_condition = false;
  char* copy = strdup(ib->buffer);
  strtok(copy, " ");
  char* next = strtok(NULL, " ");
  if (next && !strcmp(next, "where") && !parse_where(&stmt->where)) {
    free(copy); return PREPARE_SYNTAX_ERROR;
  }
  free(copy);
  return PREPARE_SUCCESS;
}

static PrepareResult prepare_delete(InputBuffer* ib, Statement* stmt) {
  stmt->type = STATEMENT_DELETE;
  stmt->where.has_condition = false;
  char* copy = strdup(ib->buffer);
  strtok(copy, " ");
  char* next = strtok(NULL, " ");
  if (!next || strcmp(next, "where") != 0 || !parse_where(&stmt->where)) {
    free(copy); return PREPARE_SYNTAX_ERROR;
  }
  free(copy);
  return PREPARE_SUCCESS;
}

static PrepareResult prepare_update(InputBuffer* ib, Statement* stmt) {
  stmt->type = STATEMENT_UPDATE;
  stmt->where.has_condition = false;
  stmt->update_username = false;
  stmt->update_email    = false;

  char* copy = strdup(ib->buffer);
  strtok(copy, " ");
  char* next = strtok(NULL, " ");
  if (!next || strcmp(next, "set") != 0) { free(copy); return PREPARE_SYNTAX_ERROR; }

  while ((next = strtok(NULL, " ")) != NULL) {
    if (!strcmp(next, "where")) {
      if (!parse_where(&stmt->where)) { free(copy); return PREPARE_SYNTAX_ERROR; }
      break;
    }
    char* eq = strchr(next, '=');
    if (!eq) { free(copy); return PREPARE_SYNTAX_ERROR; }
    *eq = '\0';
    char* field = next, *value = eq + 1;
    if (!strcmp(field, "username")) {
      if (strlen(value) > COLUMN_USERNAME_SIZE) { free(copy); return PREPARE_STRING_TOO_LONG; }
      strncpy(stmt->new_username, value, COLUMN_USERNAME_SIZE);
      stmt->new_username[COLUMN_USERNAME_SIZE] = '\0';
      stmt->update_username = true;
    } else if (!strcmp(field, "email")) {
      if (strlen(value) > COLUMN_EMAIL_SIZE) { free(copy); return PREPARE_STRING_TOO_LONG; }
      strncpy(stmt->new_email, value, COLUMN_EMAIL_SIZE);
      stmt->new_email[COLUMN_EMAIL_SIZE] = '\0';
      stmt->update_email = true;
    } else { free(copy); return PREPARE_SYNTAX_ERROR; }
  }

  if (!stmt->update_username && !stmt->update_email) { free(copy); return PREPARE_SYNTAX_ERROR; }
  if (!stmt->where.has_condition)                     { free(copy); return PREPARE_SYNTAX_ERROR; }
  free(copy);
  return PREPARE_SUCCESS;
}

PrepareResult prepare_statement(InputBuffer* ib, Statement* stmt) {
  if (!strncmp(ib->buffer, "insert",   6)) return prepare_insert(ib, stmt);
  if (!strncmp(ib->buffer, "select",   6)) return prepare_select(ib, stmt);
  if (!strncmp(ib->buffer, "delete",   6)) return prepare_delete(ib, stmt);
  if (!strncmp(ib->buffer, "update",   6)) return prepare_update(ib, stmt);
  if (!strcmp(ib->buffer,  "begin"))    { stmt->type = STATEMENT_BEGIN;    return PREPARE_SUCCESS; }
  if (!strcmp(ib->buffer,  "commit"))   { stmt->type = STATEMENT_COMMIT;   return PREPARE_SUCCESS; }
  if (!strcmp(ib->buffer,  "rollback")) { stmt->type = STATEMENT_ROLLBACK; return PREPARE_SUCCESS; }
  if (!strcmp(ib->buffer,  "stats"))    { stmt->type = STATEMENT_STATS;    return PREPARE_SUCCESS; }
  return PREPARE_UNRECOGNIZED_STATEMENT;
}

/* ============================================================
 * SQL execution
 * ============================================================ */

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

static ExecuteResult execute_insert(Statement* stmt, Table* table) {
  void* node = get_page(table->pager, table->root_page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);
  Row* row = &stmt->row_to_insert;
  Cursor* cursor = table_find(table, row->id);

  if (cursor->cell_num < num_cells &&
      *leaf_node_key(node, cursor->cell_num) == row->id) {
    free(cursor);
    return EXECUTE_DUPLICATE_KEY;
  }

  leaf_node_insert(cursor, row->id, row);
  free(cursor);
  stmt->rows_affected = 1;
  return EXECUTE_SUCCESS;
}

static ExecuteResult execute_select(Statement* stmt, Table* table) {
  const WhereClause* w = &stmt->where;
  Cursor* cursor = (w->has_condition && w->op == OP_EQ)
    ? table_find(table, w->value)
    : table_start(table);

  Row row;
  while (!cursor->end_of_table) {
    deserialize_row(cursor_value(cursor), &row);
    if (row_matches(row.id, w)) print_row(&row);
    if (w->has_condition && (w->op == OP_LT || w->op == OP_LTE) && row.id >= w->value) break;
    cursor_advance(cursor);
  }
  free(cursor);
  return EXECUTE_SUCCESS;
}

static void leaf_node_delete(Cursor* cursor) {
  void* node = get_page(cursor->table->pager, cursor->page_num);
  uint32_t num_cells = *leaf_node_num_cells(node);
  for (uint32_t i = cursor->cell_num; i < num_cells - 1; i++)
    memcpy(leaf_node_cell(node, i), leaf_node_cell(node, i + 1), LEAF_NODE_CELL_SIZE);
  (*leaf_node_num_cells(node))--;
}

static ExecuteResult execute_delete(Statement* stmt, Table* table) {
  const WhereClause* w = &stmt->where;
  uint32_t deleted = 0;
  Cursor* cursor = (w->has_condition && w->op == OP_EQ)
    ? table_find(table, w->value)
    : table_start(table);

  while (!cursor->end_of_table) {
    Row row; deserialize_row(cursor_value(cursor), &row);
    if (row_matches(row.id, w)) {
      leaf_node_delete(cursor);
      deleted++;
      void* node = get_page(cursor->table->pager, cursor->page_num);
      if (cursor->cell_num >= *leaf_node_num_cells(node)) {
        uint32_t next = *leaf_node_next_leaf(node);
        if (next == 0) cursor->end_of_table = true;
        else { cursor->page_num = next; cursor->cell_num = 0; }
      }
    } else { cursor_advance(cursor); }
  }
  free(cursor);
  stmt->rows_affected = deleted;
  db_output("%d row(s) deleted.\n", deleted);
  return EXECUTE_SUCCESS_SILENT;
}

static ExecuteResult execute_update(Statement* stmt, Table* table) {
  const WhereClause* w = &stmt->where;
  uint32_t updated = 0;
  Cursor* cursor = (w->has_condition && w->op == OP_EQ)
    ? table_find(table, w->value)
    : table_start(table);

  while (!cursor->end_of_table) {
    Row row; deserialize_row(cursor_value(cursor), &row);
    if (row_matches(row.id, w)) {
      if (stmt->update_username) strncpy(row.username, stmt->new_username, COLUMN_USERNAME_SIZE + 1);
      if (stmt->update_email)    strncpy(row.email,    stmt->new_email,    COLUMN_EMAIL_SIZE + 1);
      serialize_row(&row, cursor_value(cursor));
      updated++;
    }
    cursor_advance(cursor);
  }
  free(cursor);
  stmt->rows_affected = updated;
  db_output("%d row(s) updated.\n", updated);
  return EXECUTE_SUCCESS_SILENT;
}

static void execute_stats(Table* table) {
  Pager* p = table->pager;
  time_t uptime = time(NULL) - g_stats.start_time;
  uint64_t total = p->stat_hits + p->stat_misses;
  double hit_rate = total > 0 ? (double)p->stat_hits / (double)total * 100.0 : 0.0;

  db_output("=== Database Stats ===\n");
  db_output("Uptime:         %lld s\n",   (long long)uptime);
  db_output("Total queries:  %llu\n",     (unsigned long long)g_stats.total_queries);
  db_output("Rows inserted:  %llu\n",     (unsigned long long)g_stats.rows_inserted);
  db_output("Rows deleted:   %llu\n",     (unsigned long long)g_stats.rows_deleted);
  db_output("Rows updated:   %llu\n",     (unsigned long long)g_stats.rows_updated);
  db_output("Cache size:     %d pages\n", CACHE_SIZE);
  db_output("Cache in use:   %u pages\n", p->cache_count);
  db_output("Cache hits:     %llu\n",     (unsigned long long)p->stat_hits);
  db_output("Cache misses:   %llu\n",     (unsigned long long)p->stat_misses);
  db_output("Cache hit rate: %.1f%%\n",   hit_rate);
  db_output("Evictions:      %llu\n",     (unsigned long long)p->stat_evictions);
}

ExecuteResult execute_statement(Statement* stmt, Table* table) {
  switch (stmt->type) {
    case STATEMENT_INSERT:   return execute_insert(stmt, table);
    case STATEMENT_SELECT:   return execute_select(stmt, table);
    case STATEMENT_DELETE:   return execute_delete(stmt, table);
    case STATEMENT_UPDATE:   return execute_update(stmt, table);
    case STATEMENT_BEGIN:    txn_begin(table->pager);    return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_COMMIT:   txn_commit(table->pager);   return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_ROLLBACK: txn_rollback(table->pager); return EXECUTE_SUCCESS_SILENT;
    case STATEMENT_STATS:    execute_stats(table);       return EXECUTE_SUCCESS_SILENT;
  }
  return EXECUTE_SUCCESS;
}

/* ============================================================
 * Meta commands  (.exit  .btree  .constants  .log  .cache)
 * ============================================================ */

MetaCommandResult do_meta_command(InputBuffer* ib, Table* table) {
  if (!strcmp(ib->buffer, ".exit")) {
    return META_COMMAND_SUCCESS;

  } else if (!strcmp(ib->buffer, ".btree")) {
    db_output("Tree:\n");
    print_tree(table->pager, 0, 0);
    return META_COMMAND_SUCCESS;

  } else if (!strcmp(ib->buffer, ".constants")) {
    printf("Constants:\n");
    print_constants();
    return META_COMMAND_SUCCESS;

  } else if (!strcmp(ib->buffer, ".log")) {
    FILE* f = fopen(table->pager->log_filename, "r");
    if (!f) { db_output("No query log yet.\n"); return META_COMMAND_SUCCESS; }
    #define LOG_TAIL 20
    char lines[LOG_TAIL][256];
    int count = 0, idx = 0;
    while (fgets(lines[idx], sizeof(lines[idx]), f)) { idx = (idx + 1) % LOG_TAIL; count++; }
    fclose(f);
    int start = count < LOG_TAIL ? 0 : idx;
    int n     = count < LOG_TAIL ? count : LOG_TAIL;
    db_output("Last %d queries:\n", n);
    for (int i = 0; i < n; i++) db_output("  %s", lines[(start + i) % LOG_TAIL]);
    return META_COMMAND_SUCCESS;

  } else if (!strcmp(ib->buffer, ".cache")) {
    db_output("Cache stats:\n");
    db_output("  size:      %d pages\n", CACHE_SIZE);
    db_output("  in use:    %u pages\n", table->pager->cache_count);
    db_output("  hits:      %llu\n", (unsigned long long)table->pager->stat_hits);
    db_output("  misses:    %llu\n", (unsigned long long)table->pager->stat_misses);
    db_output("  evictions: %llu\n", (unsigned long long)table->pager->stat_evictions);
    return META_COMMAND_SUCCESS;
  }

  return META_COMMAND_UNRECOGNIZED_COMMAND;
}

/* ============================================================
 * process_command — shared core for REPL, server, and tests
 * ============================================================ */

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

bool process_command(Table* table, const char* cmd) {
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

  Statement stmt;
  switch (prepare_statement(&buf, &stmt)) {
    case PREPARE_SUCCESS:                break;
    case PREPARE_NEGATIVE_ID:            db_output("ID must be positive.\n");                     return false;
    case PREPARE_STRING_TOO_LONG:        db_output("String is too long.\n");                      return false;
    case PREPARE_SYNTAX_ERROR:           db_output("Syntax error. Could not parse statement.\n"); return false;
    case PREPARE_UNRECOGNIZED_STATEMENT: db_output("Unrecognized keyword at start of '%s'.\n", cmd); return false;
  }

  clock_t t0 = clock();
  ExecuteResult res = execute_statement(&stmt, table);
  double elapsed_ms = (double)(clock() - t0) / CLOCKS_PER_SEC * 1000.0;

  const char* result_str = "ok";
  switch (res) {
    case EXECUTE_SUCCESS:       db_output("Executed.\n"); break;
    case EXECUTE_SUCCESS_SILENT: break;
    case EXECUTE_DUPLICATE_KEY: db_output("Error: Duplicate key.\n"); result_str = "duplicate key"; break;
    case EXECUTE_TABLE_FULL:    db_output("Error: Table full.\n");    result_str = "table full";    break;
  }

  g_stats.total_queries++;
  if (res == EXECUTE_SUCCESS || res == EXECUTE_SUCCESS_SILENT) {
    if (stmt.type == STATEMENT_INSERT) g_stats.rows_inserted += stmt.rows_affected;
    if (stmt.type == STATEMENT_DELETE) g_stats.rows_deleted  += stmt.rows_affected;
    if (stmt.type == STATEMENT_UPDATE) g_stats.rows_updated  += stmt.rows_affected;
  }

  query_log(table->pager, cmd, result_str, elapsed_ms);
  unpin_all(table->pager);
  return false;
}
