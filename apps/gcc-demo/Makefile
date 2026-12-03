# Avatar OS GCC/G++ demo project
#
# On the guest:
#   cd /root/demo
#   make
#   ./hello
#   ./hello++
#   make clean

CC      ?= gcc
CXX     ?= g++
CFLAGS  ?= -O2 -Wall -Wextra
CXXFLAGS?= -O2 -Wall -Wextra

all: hello hello++

hello: main.o util.o
	$(CC) $(CFLAGS) -o $@ $^

main.o: main.c util.h
	$(CC) $(CFLAGS) -c $< -o $@

util.o: util.c util.h
	$(CC) $(CFLAGS) -c $< -o $@

hello++: main.cpp
	$(CXX) $(CXXFLAGS) -o $@ $<

clean:
	rm -f *.o hello hello++

.PHONY: all clean
