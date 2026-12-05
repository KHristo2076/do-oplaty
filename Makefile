CXX = clang++
CXXFLAGS ?=
QUALITY_FLAGS := -std=c++20 -Wall -Wextra -Wpedantic -Werror -g -O0 \
	-fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all \
	-fprofile-instr-generate -fcoverage-mapping
LLVM_DRIVER := $(if $(shell command -v xcrun),xcrun)
LLVM_COV ?= $(LLVM_DRIVER) llvm-cov
LLVM_PROFDATA ?= $(LLVM_DRIVER) llvm-profdata

PRODUCT_DIRS := $(wildcard src include)
PRODUCT_CPP := $(if $(wildcard src),$(shell find src -type f -name '*.cpp' | sort))
TEST_CPP := $(if $(wildcard tests),$(shell find tests -type f -name '*.cpp' | sort))
APP_MAIN := $(filter src/main.cpp,$(PRODUCT_CPP))
CORE_CPP := $(filter-out src/main.cpp,$(PRODUCT_CPP))
QUALITY_CXX = $(CXX) $(CPPFLAGS) $(CXXFLAGS) $(QUALITY_FLAGS) -Isrc -Iinclude $(PG_INCLUDES)
QUALITY_MAKEFILE := $(CURDIR)/Makefile
DEPS_PREFIX ?= $(if $(wildcard /opt/homebrew/include),/opt/homebrew,/usr/local)
WEB_INCLUDES = -isystem "$(DEPS_PREFIX)/include" -I"$$("$(PG_CONFIG)" --includedir)"
WEB_LIBS = -L"$(DEPS_PREFIX)/lib" -L"$$("$(PG_CONFIG)" --libdir)" -lpq -lcurl -ljson-c

.PHONY: check check-toolchain _check-cpp
check: PG_INCLUDES = $(WEB_INCLUDES)
check: PG_LIBS = $(WEB_LIBS)
check: SETUP_RUNNER = $(WITH_TEST_POSTGRES);
check: RUN_TEST = with_test_postgres db/schema.sql
_check-cpp: RUN_TEST = env -i PATH="$$PATH"
check _check-cpp:
	@test -n "$(PRODUCT_DIRS)" && test -n "$(TEST_CPP)" || \
		{ echo 'make check needs product code in src/ or include/ and a C++ test runner in tests/.' >&2; exit 1; }
	@set -eu; work=$$(mktemp -d); trap 'rm -rf "$$work"' EXIT; \
	set --; app=''; \
	if test -n "$(APP_MAIN)"; then \
		app="$$work/app"; \
		$(QUALITY_CXX) $(PRODUCT_CPP) $(LDFLAGS) $(LDLIBS) $(PG_LIBS) -o "$$app"; \
		set -- "-object=$$app"; \
	fi; \
	printf '%s\n' '[clang]' '!fun:main' > "$$work/test-profile.list"; \
	$(QUALITY_CXX) -fprofile-list="$$work/test-profile.list" $(CORE_CPP) $(TEST_CPP) \
		$(LDFLAGS) $(LDLIBS) $(PG_LIBS) -o "$$work/tests"; \
	$(SETUP_RUNNER) \
	$(RUN_TEST) env DO_OPLATY_TEST_APP="$$app" LLVM_PROFILE_FILE="$$work/%m-%p.profraw" "$$work/tests"; \
	$(LLVM_PROFDATA) merge -sparse "$$work"/*.profraw -o "$$work/tests.profdata"; \
	$(LLVM_COV) export "$$work/tests" "$$@" -instr-profile="$$work/tests.profdata" \
		-summary-only --sources $(PRODUCT_DIRS) > "$$work/coverage.json"; \
	jq -r --arg root "$$(pwd -P)/" '.data[0].files[] | "\(.filename | ltrimstr($$root))  \(.summary.lines.covered)/\(.summary.lines.count)"' "$$work/coverage.json"; \
	jq -r '.data[0].totals.lines | "Product lines covered: \(.covered)/\(.count) (\((.percent * 100 | round) / 100)%); required: 80%"' "$$work/coverage.json"; \
	jq -e '.data[0].totals.lines | .count > 0 and (.covered * 100 >= .count * 80)' "$$work/coverage.json" >/dev/null

check-toolchain:
	@set -eu; work=$$(mktemp -d); trap 'rm -rf "$$work"' EXIT; \
	mkdir -p "$$work/src" "$$work/tests"; \
	printf '%s\n' 'int identity(int value) { return value; }' > "$$work/src/identity.cpp"; \
	printf '%s\n' 'int identity(int);' 'int main() { return identity(7) == 7 ? 0 : 1; }' > "$$work/tests/main.cpp"; \
	$(MAKE) --no-print-directory -C "$$work" -f "$(QUALITY_MAKEFILE)" _check-cpp

-include tools/postgres.mk

.PHONY: build run
build: build/do-oplaty

build/do-oplaty: $(PRODUCT_CPP) $(wildcard src/*.hpp) Makefile
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -pthread $(CPPFLAGS) $(CXXFLAGS) \
		-Isrc -Iinclude $(WEB_INCLUDES) $(PRODUCT_CPP) $(LDFLAGS) $(WEB_LIBS) $(LDLIBS) -o "$@"

run: build
	./build/do-oplaty

-include tools/demo.mk

.PHONY: measure
measure: build/measure
	@set -eu; $(WITH_TEST_POSTGRES); \
	log=build/measure.log; date -u '+run_utc=%Y-%m-%dT%H:%M:%SZ' > "$$log"; \
	if with_test_postgres db/schema.sql ./build/measure >> "$$log" 2>&1; then \
		cat "$$log"; \
	else \
		cat "$$log" >&2; exit 1; \
	fi

build/measure: tools/measure.cpp src/orders.cpp src/orders.hpp Makefile
	@mkdir -p build
	$(CXX) -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror $(CPPFLAGS) $(CXXFLAGS) \
		-Isrc $(WEB_INCLUDES) tools/measure.cpp src/orders.cpp $(LDFLAGS) $(WEB_LIBS) $(LDLIBS) -o "$@"
