CXX ?= c++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Werror
CC ?= cc
CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra
CIVETWEB_DIR := ../third_party/cspot/cspot/bell/external/civetweb

.PHONY: all clean
all: spotify_core_test civetweb_ws_shutdown_test

spotify_core_test: spotify_core_test.cpp ../src/player/spotify_core.hpp ../src/player/spotify_provider.h ../src/player/spotify/soloist_pcm_wire.hpp
	$(CXX) $(CXXFLAGS) -o $@ spotify_core_test.cpp

civetweb_ws_shutdown_test: civetweb_ws_shutdown_test.c $(CIVETWEB_DIR)/civetweb.c $(CIVETWEB_DIR)/include/civetweb.h $(CIVETWEB_DIR)/include/civetdefines.h
	$(CC) $(CFLAGS) -fsanitize=address -fno-omit-frame-pointer -pthread \
		-I$(CIVETWEB_DIR)/include -o $@ \
		$(CIVETWEB_DIR)/civetweb.c civetweb_ws_shutdown_test.c

clean:
	rm -f spotify_core_test civetweb_ws_shutdown_test
