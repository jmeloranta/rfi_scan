# Cross-platform Makefile for rfi_scan (Linux, macOS, Windows via MSYS2/MinGW-w64)
#
# Dependencies: libserialport + pkg-config
#   Debian/Ubuntu: sudo apt install libserialport-dev pkg-config
#   Fedora:        sudo dnf install libserialport-devel pkgconf
#   Arch:          sudo pacman -S libserialport
#   macOS:         brew install libserialport pkg-config
#   Windows:       in an MSYS2 UCRT64 shell:
#                  pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make \
#                            mingw-w64-ucrt-x86_64-libserialport mingw-w64-ucrt-x86_64-pkg-config
#                  then run: mingw32-make

ifeq ($(origin CC),default)
  CC = gcc
endif
CFLAGS  ?= -O2 -Wall -Wextra
CFLAGS  += -std=gnu11
PREFIX  ?= /usr/local/bin
SRC      = rfi_scan.c

# libserialport flags from pkg-config
SP_CFLAGS := $(shell pkg-config --cflags libserialport 2>/dev/null)
SP_LIBS   := $(shell pkg-config --libs libserialport 2>/dev/null)
ifeq ($(SP_LIBS),)
  SP_LIBS = -lserialport
endif

# Platform detection
UNAME_S := $(shell uname -s 2>/dev/null)
ifneq (,$(or $(filter Windows_NT,$(OS)),$(findstring MINGW,$(UNAME_S)),$(findstring MSYS,$(UNAME_S))))
  TARGET  = rfi_scan.exe
  LDLIBS += -lws2_32
else
  TARGET  = rfi_scan
endif

# Windows builds are expected to run from an MSYS2 shell, which provides rm
RM = rm -f

# macOS: Homebrew lives in different prefixes on Apple Silicon vs Intel;
# pkg-config usually finds it, but fall back to common paths if it did not.
ifeq ($(UNAME_S),Darwin)
  ifeq ($(SP_CFLAGS),)
    BREW_PREFIX := $(shell brew --prefix 2>/dev/null)
    ifneq ($(BREW_PREFIX),)
      SP_CFLAGS = -I$(BREW_PREFIX)/include
      SP_LIBS   = -L$(BREW_PREFIX)/lib -lserialport
    endif
  endif
endif

.PHONY: all clean install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(SP_CFLAGS) -o $(TARGET) $(SRC) $(SP_LIBS) $(LDLIBS)

install: $(TARGET)
	install -m 0755 $(TARGET) $(PREFIX)/$(TARGET)

uninstall:
	rm -f $(PREFIX)/$(TARGET)

clean:
	$(RM) $(TARGET)
