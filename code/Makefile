CXXFLAGS ?= -O2 -Wall -Wextra -std=c++23

TARGET := sim.out
SOURCES := sim.cpp iommu_api.cpp trace.cpp mm.cpp dma.cpp

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SOURCES) iommu_api.hpp trace.hpp mm.hpp shared.hpp dma.hpp
	$(CXX) $(CXXFLAGS) $(SOURCES) -o $@

clean:
	rm -f $(TARGET)
