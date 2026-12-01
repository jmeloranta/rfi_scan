CC      = gcc
CFLAGS  = -O2 -Wall -Wextra -std=gnu11
TARGET  = rfi_scan
SRC     = rfi_scan.c
PREFIX  = /usr/local/bin

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $(TARGET) $(SRC)

install: $(TARGET)
	install -m 0755 $(TARGET) $(PREFIX)/$(TARGET)

uninstall:
	rm -f $(PREFIX)/$(TARGET)

clean:
	rm -f $(TARGET)
