CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra
CXXFLAGS += -std=c++17 $(shell pkg-config --cflags gtk+-3.0)
LDLIBS   += $(shell pkg-config --libs gtk+-3.0)

PREFIX ?= /usr/local

launchpad: launchpad.cpp
	$(CXX) $(CXXFLAGS) $< -o $@ $(LDLIBS)

install: launchpad
	install -Dm755 launchpad $(DESTDIR)$(PREFIX)/bin/launchpad

clean:
	rm -f launchpad

.PHONY: install clean
