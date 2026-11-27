CXXFLAGS ?= -O2 -Wall -Wextra -std=c++23

TARGET := sim.out
BUILD_DIR := build
LIBRARY := $(BUILD_DIR)/libpgtable_sim.a
LIB_SOURCES := iommu_api.cpp trace.cpp mm.cpp dma.cpp
LIB_OBJECTS := $(LIB_SOURCES:%.cpp=$(BUILD_DIR)/%.o)

SIM_SOURCES := $(wildcard sims/*.cpp)
SIM_OBJECTS := $(SIM_SOURCES:%.cpp=$(BUILD_DIR)/%.o)
SIM_TARGETS := $(SIM_SOURCES:.cpp=.out)

OBJECTS := $(LIB_OBJECTS) $(BUILD_DIR)/sim.o $(SIM_OBJECTS)
DEPS := $(OBJECTS:.o=.d)

.PHONY: all sims clean
.SECONDARY: $(OBJECTS)

all: $(TARGET) $(SIM_TARGETS)

sims: $(SIM_TARGETS)

$(TARGET): $(BUILD_DIR)/sim.o $(LIBRARY)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

sims/%.out: $(BUILD_DIR)/sims/%.o $(LIBRARY)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(LIBRARY): $(LIB_OBJECTS)
	$(AR) rcs $@ $^

$(BUILD_DIR)/%.o: %.cpp
	mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) -I. $(CXXFLAGS) -MMD -MP -c $< -o $@

clean:
	rm -f $(TARGET) $(SIM_TARGETS) $(LIBRARY) $(OBJECTS) $(DEPS)

-include $(DEPS)
