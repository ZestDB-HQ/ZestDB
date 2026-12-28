ifeq ($(DEBUG), 1)
    BUILD_TYPE = Debug
else
    BUILD_TYPE = Release
endif

BUILD_ROOT = build
# WSL reads and writes the Windows disks very slowly: from there, build in the Linux home instead
ifneq ($(WSL_DISTRO_NAME),)
ifneq ($(filter /mnt/%,$(CURDIR)),)
    EMPTY =
    BUILD_ROOT = $(HOME)/.cache/zestdb-build$(subst $(EMPTY) ,_,$(CURDIR))
endif
endif
BUILD_DIR = $(BUILD_ROOT)/$(BUILD_TYPE)
OUTPUT = bin/zestdb
# A plain --parallel makes `make` start every file at once, and each compiler takes up to 1.5 GB
JOBS ?= 6

all: $(BUILD_DIR)/CMakeCache.txt
	cmake --build $(BUILD_DIR) --target zestdb --parallel $(JOBS)

$(BUILD_DIR)/CMakeCache.txt:
	cmake -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)

tests: $(BUILD_DIR)/CMakeCache.txt
	cmake --build $(BUILD_DIR) --parallel $(JOBS)
	ctest --test-dir $(BUILD_DIR) --parallel $(JOBS) --output-on-failure

clean:
	rm -rf build $(BUILD_ROOT) bin obj test_bin

run: all
	./$(OUTPUT)

format:
	find . -type d \( -name lib -o -name build \) -prune -o -type f \( -name "*.cpp" -o -name "*.hpp" \) -exec clang-format -i {} +

.PHONY: all clean run format tests
