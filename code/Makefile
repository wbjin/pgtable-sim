CXXFLAGS ?= -O2 -Wall -Wextra -std=c++23

TARGET := sim.out
SOURCES := sim.cpp iommu_api.cpp trace.cpp mm.cpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SOURCES) iommu_api.hpp trace.hpp mm.hpp shared.hpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(SOURCES) $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -f $(TARGET)
