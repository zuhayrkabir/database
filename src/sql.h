#ifndef SQL_H
#define SQL_H

/* ============================================================
 * sql.h — SQL parsing, execution, meta commands, and stats
 * ============================================================ */

#include "pager.h"
#include "btree.h"

/* Parse one SQL statement into a Statement struct. */
PrepareResult prepare_statement(InputBuffer* input_buffer, Statement* statement);

/* Execute an already-parsed statement. */
ExecuteResult execute_statement(Statement* statement, Table* table);

/* Handle dot-commands (.exit, .btree, .cache, .log, .constants). */
MetaCommandResult do_meta_command(InputBuffer* input_buffer, Table* table);

/* Run a single command string; returns true if .exit was received. */
bool process_command(Table* table, const char* cmd);

/* InputBuffer helpers for the embedded REPL. */
InputBuffer* new_input_buffer(void);
void         close_input_buffer(InputBuffer* input_buffer);
void         read_input(InputBuffer* input_buffer);
void         print_prompt(void);

#endif /* SQL_H */
