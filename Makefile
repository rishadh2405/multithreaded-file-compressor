CXX      = g++
CXXFLAGS = -std=c++17 -O2 -Wall -Wextra -pthread

all: simple_mtz mtz_advanced

simple_mtz: src/simple_mtz.cpp
	$(CXX) $(CXXFLAGS) $< -o $@

mtz_advanced: src/mtz_advanced.cpp
	$(CXX) $(CXXFLAGS) $< -o $@

clean:
	rm -f simple_mtz mtz_advanced
