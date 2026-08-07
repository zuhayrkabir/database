#ifndef SERVER_H
#define SERVER_H

/* ============================================================
 * server.h — TCP client-server networking
 *
 * Server: one thread per client, serialized via g_db_lock.
 *         Wire protocol: [uint32_t length (big-endian)][payload bytes]
 * Client: connects and proxies stdin/stdout to the server.
 * ============================================================ */

#include <stdint.h>
#include "platform.h"

extern db_mutex_t g_db_lock;

void run_server(uint16_t port, const char* db_filename);
void run_client(const char* host, uint16_t port);

#endif /* SERVER_H */
