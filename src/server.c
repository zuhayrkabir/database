#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "server.h"
#include "sql.h"

db_mutex_t g_db_lock;

/* ============================================================
 * Wire protocol helpers
 * Wire format: [uint32_t len (big-endian)][payload bytes]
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
 * Per-client thread
 * ============================================================ */

typedef struct {
  Table*             table;
  sock_t             client;
  struct sockaddr_in addr;
} ClientArgs;

#ifdef _WIN32
static DWORD WINAPI handle_client(LPVOID arg) {
#else
static void* handle_client(void* arg) {
#endif
  ClientArgs* ca     = (ClientArgs*)arg;
  Table*  table      = ca->table;
  sock_t  client     = ca->client;
  printf("[server] Client connected from %s\n", inet_ntoa(ca->addr.sin_addr));
  free(ca);

  while (true) {
    char* cmd = net_recv_msg(client, NULL);
    if (!cmd) break;

    /* Acquire lock: only one command runs at a time. */
    mutex_lock(&g_db_lock);
    g_out_len = 0;
    g_capture = true;
    bool should_exit = process_command(table, cmd);
    g_capture = false;
    /* Copy response before releasing the lock so g_out_buf is safe. */
    char     response[OUTPUT_BUF_SIZE];
    uint32_t resp_len = (uint32_t)g_out_len;
    memcpy(response, g_out_buf, resp_len);
    mutex_unlock(&g_db_lock);

    free(cmd);
    net_send_msg(client, response, resp_len);

    if (should_exit) {
      sock_close(client);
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

/* ============================================================
 * run_server
 * ============================================================ */

void run_server(uint16_t port, const char* db_filename) {
#ifdef _WIN32
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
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
  if (listen(server, 5) < 0) { printf("listen() failed\n"); exit(EXIT_FAILURE); }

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
    if (t) CloseHandle(t);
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
 * run_client
 * ============================================================ */

void run_client(const char* host, uint16_t port) {
#ifdef _WIN32
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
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
    printf("db > "); fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) break;
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
    if (len == 0) continue;

    if (!net_send_msg(s, line, (uint32_t)len)) break;
    char* response = net_recv_msg(s, NULL);
    if (!response) break;
    fputs(response, stdout);
    bool done = !strcmp(line, ".exit");
    free(response);
    if (done) break;
  }

  sock_close(s);
#ifdef _WIN32
  WSACleanup();
#endif
}
