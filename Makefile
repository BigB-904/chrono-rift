# make         build bin/arbiter, bin/hip and bin/asp
# make run     build, then start the game (asks for the party size)
# make demo    build, then watch a 2-player game play itself (--autoplay)
# make clean   remove bin/
#
# Needs Linux (or WSL) and SFML 2.5+ or SFML 3: sudo apt install libsfml-dev

CXX      ?= g++
CXXFLAGS ?= -std=c++17 -Wall -Wextra -O2
SFML     := -lsfml-graphics -lsfml-window -lsfml-system
HEADERS  := src/shared_memory.h

.PHONY: all run demo clean

all: bin/arbiter bin/hip bin/asp

bin/arbiter: src/arbiter.cpp $(HEADERS) | bin
	$(CXX) $(CXXFLAGS) -pthread $< -o $@ $(SFML) -lrt

bin/hip: src/hip.cpp $(HEADERS) | bin
	$(CXX) $(CXXFLAGS) -pthread $< -o $@ -lrt

bin/asp: src/asp.cpp $(HEADERS) | bin
	$(CXX) $(CXXFLAGS) -pthread $< -o $@ -lrt

bin:
	mkdir -p bin

run: all
	./bin/arbiter

demo: all
	./bin/arbiter 2 1 --autoplay

clean:
	rm -rf bin
