#ifndef TYPES_H
#define TYPES_H

/* ============================================================
 * types.h — core data types shared across all modules
 * ============================================================ */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <time.h>
#include "platform.h"

/* ---- Row layout ------------------------------------------ */
#define COLUMN_USERNAME_SIZE 32
#define COLUMN_EMAIL_SIZE    255

typedef struct {
  uint32_t id;
  char username[COLUMN_USERNAME_SIZE + 1];
  char email[COLUMN_EMAIL_SIZE + 1];
} Row;

/* ---- WHERE clause ---------------------------------------- */
typedef enum { OP_EQ, OP_GT, OP_LT, OP_GTE, OP_LTE } Operator;

typedef struct {
  bool     has_condition;
  Operator op;
  uint32_t value;
} WhereClause;

/* ---- Statement ------------------------------------------- */
typedef enum {
  STATEMENT_INSERT, STATEMENT_SELECT, STATEMENT_DELETE, STATEMENT_UPDATE,
  STATEMENT_BEGIN,  STATEMENT_COMMIT, STATEMENT_ROLLBACK,
  STATEMENT_STATS
} StatementType;

typedef struct {
  StatementType type;
  Row           row_to_insert;
  WhereClause   where;
  bool          update_username;
  bool          update_email;
  char          new_username[COLUMN_USERNAME_SIZE + 1];
  char          new_email[COLUMN_EMAIL_SIZE + 1];
  uint32_t      rows_affected;  /* filled by execute_* for stats */
} Statement;

/* ---- Result enums ---------------------------------------- */
typedef enum {
  EXECUTE_SUCCESS,
  EXECUTE_SUCCESS_SILENT,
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

/* ---- Input buffer ---------------------------------------- */
typedef struct {
  char*  buffer;
  size_t buffer_length;
  size_t input_length;
} InputBuffer;

/* ---- Global stats ---------------------------------------- */
typedef struct {
  uint64_t total_queries;
  uint64_t rows_inserted;
  uint64_t rows_deleted;
  uint64_t rows_updated;
  time_t   start_time;
} DbStats;

extern DbStats    g_stats;

/* ---- Output capture -------------------------------------- */
#define OUTPUT_BUF_SIZE (256 * 1024)

extern char   g_out_buf[OUTPUT_BUF_SIZE];
extern size_t g_out_len;
extern bool   g_capture;

void db_output(const char* fmt, ...);

/* ---- Page / storage constants ---------------------------- */
#define PAGE_SIZE        4096
#define TABLE_MAX_PAGES  100
#define INVALID_PAGE_NUM UINT32_MAX

/* ---- Row serialisation constants ------------------------- */
#define size_of_attribute(Struct, Attribute) sizeof(((Struct*)0)->Attribute)

#define ID_SIZE         size_of_attribute(Row, id)
#define USERNAME_SIZE   size_of_attribute(Row, username)
#define EMAIL_SIZE      size_of_attribute(Row, email)
#define ID_OFFSET       0
#define USERNAME_OFFSET (ID_OFFSET + ID_SIZE)
#define EMAIL_OFFSET    (USERNAME_OFFSET + USERNAME_SIZE)
#define ROW_SIZE        (ID_SIZE + USERNAME_SIZE + EMAIL_SIZE)

#endif /* TYPES_H */
