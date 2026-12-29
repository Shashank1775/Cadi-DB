VERSION ?= 0.1.0
BUILD_DIR ?= build
ASAN_DIR ?= build-asan
TSAN_DIR ?= build-tsan
CMAKE ?= cmake
GENERATOR ?= $(shell command -v ninja >/dev/null 2>&1 && echo Ninja || echo "Unix Makefiles")

.DEFAULT_GOAL := build
.PHONY: build configure test asan tsan bench bench-quick run docker compose-up compose-down node-test clean

configure:
	$(CMAKE) -S . -B $(BUILD_DIR) -G "$(GENERATOR)" -DCMAKE_BUILD_TYPE=Release -DCADICONT_VERSION=$(VERSION)

build: configure
	$(CMAKE) --build $(BUILD_DIR)
	mkdir -p bin
	cp $(BUILD_DIR)/cadicont $(BUILD_DIR)/cadibench bin/

test: build
	cd $(BUILD_DIR) && ctest --output-on-failure

# Debug build of every test with AddressSanitizer and UndefinedBehaviorSanitizer.
asan:
	$(CMAKE) -S . -B $(ASAN_DIR) -G "$(GENERATOR)" -DCMAKE_BUILD_TYPE=Debug -DCADICONT_SANITIZE=ON
	$(CMAKE) --build $(ASAN_DIR)
	cd $(ASAN_DIR) && UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 ctest --output-on-failure

# ThreadSanitizer on the two suites that use threads (the same as the CI job).
tsan:
	$(CMAKE) -S . -B $(TSAN_DIR) -G "$(GENERATOR)" -DCMAKE_BUILD_TYPE=Debug \
		-DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1" \
		-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
	$(CMAKE) --build $(TSAN_DIR) --target lsm_test server_test
	$(TSAN_DIR)/lsm_test
	$(TSAN_DIR)/server_test

bench: build
	./bin/cadibench all -json bench.json

bench-quick: build
	./bin/cadibench all -quick -json bench-quick.json

run: build
	./bin/cadicont -data ./data

docker:
	docker build --build-arg VERSION=$(VERSION) -t cadicont:$(VERSION) -t cadicont:latest .

compose-up:
	docker compose up -d --build

compose-down:
	docker compose down

node-test:
	cd clients/node && npm test

clean:
	rm -rf bin $(BUILD_DIR) $(ASAN_DIR)
