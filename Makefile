CC     = gcc
CFLAGS = -Wall -Wextra -Isrc
SRCS   = src/pager.c src/btree.c src/sql.c src/server.c src/main.c

ifeq ($(OS),Windows_NT)
    TARGET = database.exe
    LIBS   = -lws2_32
else
    TARGET = database
    LIBS   = -lpthread
endif

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) -o $@ $^ $(LIBS)

clean:
	rm -f $(TARGET) src/*.o
