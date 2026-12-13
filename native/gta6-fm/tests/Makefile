CXX ?= c++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Werror

.PHONY: all clean
all: spotify_core_test

spotify_core_test: spotify_core_test.cpp ../src/player/spotify_core.hpp
	$(CXX) $(CXXFLAGS) -o $@ spotify_core_test.cpp

clean:
	rm -f spotify_core_test
