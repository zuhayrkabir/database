#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sql.h"
#include "server.h"

/* ============================================================
 * main — dispatch to server, client, or embedded REPL mode
 * ============================================================ */

int main(int argc, char* argv[]) {
  /* --server PORT DBFILE */
  if (argc == 4 && !strcmp(argv[1], "--server")) {
    run_server((uint16_t)atoi(argv[2]), argv[3]);
    return 0;
  }

  /* --client HOST PORT */
  if (argc == 4 && !strcmp(argv[1], "--client")) {
    run_client(argv[2], (uint16_t)atoi(argv[3]));
    return 0;
  }

  /* Embedded REPL: ./database mydb.db */
  if (argc < 2) {
    printf("Usage:\n");
    printf("  %s <dbfile>                    -- embedded REPL\n", argv[0]);
    printf("  %s --server <port> <dbfile>    -- TCP server\n",    argv[0]);
    printf("  %s --client <host> <port>      -- TCP client\n",    argv[0]);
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
