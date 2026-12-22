CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wpedantic -D_FORTIFY_SOURCE=2 -fstack-protector-strong
LDFLAGS ?= -Wl,-z,relro,-z,now

TARGET := v380-stream
OBJS := main.o aes.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) $(OBJS) $(LDFLAGS) -o $@

main.o: main.cpp aes.h
	$(CXX) $(CXXFLAGS) -c main.cpp -o $@

aes.o: aes.cpp aes.h
	$(CXX) $(CXXFLAGS) -c aes.cpp -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
