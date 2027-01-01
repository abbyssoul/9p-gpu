# Phase 0 throwaway spike: GPU worker process behaviour on Linux
# Zero external dependencies beyond a C++23 compiler and libOpenCL.
# Copy this directory to any AMD, NVIDIA, or Intel Linux host and run:
#   make && ./gpu-spike-driver

CXX      ?= g++
CXXFLAGS ?= -std=c++23 -O2 -Wall -Wextra -Wpedantic -pthread
LDFLAGS  ?= -pthread
LDLIBS   ?= -lOpenCL

BINARIES := gpu-spike-driver gpu-spike-worker

.PHONY: all clean

all: $(BINARIES)

gpu-spike-driver: driver.cpp protocol.hpp
	$(CXX) $(CXXFLAGS) -o $@ driver.cpp $(LDFLAGS) $(LDLIBS)

gpu-spike-worker: worker.cpp protocol.hpp
	$(CXX) $(CXXFLAGS) -o $@ worker.cpp $(LDFLAGS) $(LDLIBS)

clean:
	rm -f $(BINARIES)
