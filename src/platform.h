#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>
#include <stdbool.h>

/* ============================================================
 * platform.h — OS abstraction layer
 *
 * Provides uniform types and macros for file handles, sockets,
 * mutexes, and threads across Windows and POSIX systems.
 * ============================================================ */

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>

  typedef HANDLE   db_file_t;
  typedef SOCKET   sock_t;
  typedef HANDLE   db_thread_t;
  typedef CRITICAL_SECTION db_mutex_t;

  #define DB_INVALID_FILE  INVALID_HANDLE_VALUE
  #define SOCK_INVALID     INVALID_SOCKET
  #define sock_close       closesocket
  #define sock_error       WSAGetLastError()

  #define mutex_init(m)    InitializeCriticalSection(m)
  #define mutex_lock(m)    EnterCriticalSection(m)
  #define mutex_unlock(m)  LeaveCriticalSection(m)
  #define mutex_destroy(m) DeleteCriticalSection(m)
#else
  #include <fcntl.h>
  #include <unistd.h>
  #include <sys/stat.h>
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <pthread.h>

  typedef int          db_file_t;
  typedef int          sock_t;
  typedef pthread_t    db_thread_t;
  typedef pthread_mutex_t db_mutex_t;

  #define DB_INVALID_FILE  (-1)
  #define SOCK_INVALID     (-1)
  #define sock_close       close
  #define sock_error       errno

  #define mutex_init(m)    pthread_mutex_init(m, NULL)
  #define mutex_lock(m)    pthread_mutex_lock(m)
  #define mutex_unlock(m)  pthread_mutex_unlock(m)
  #define mutex_destroy(m) pthread_mutex_destroy(m)
#endif

#define INPUT_BUF_SIZE 1024

#endif /* PLATFORM_H */
