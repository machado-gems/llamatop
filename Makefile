# Makefile for llamatop - Ollama monitor top/btop program

CC      ?= cc
CFLAGS  ?= -Wall -Wextra -O2
LDFLAGS ?=
PREFIX  ?= /usr/local

TARGET = llamatop
SRC    = llamatop.c

.PHONY: all clean run install uninstall

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

run: $(TARGET)
	@./$(TARGET)

install: $(TARGET)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -f $(TARGET)
