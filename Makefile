VERSION ?= 0.1.0
LDFLAGS = -s -w -X main.version=$(VERSION)

.DEFAULT_GOAL := build
.PHONY: build test race vet bench bench-quick run cross docker compose-up compose-down node-test clean

build:
	CGO_ENABLED=0 go build -trimpath -ldflags "$(LDFLAGS)" -o bin/cadicont ./cmd/cadicont
	CGO_ENABLED=0 go build -trimpath -ldflags "$(LDFLAGS)" -o bin/cadibench ./cmd/cadibench

test:
	go test ./...

race:
	go test -race ./...

vet:
	go vet ./...
	test -z "$$(gofmt -l .)"

bench:
	go run ./cmd/cadibench all -json bench.json

bench-quick:
	go run ./cmd/cadibench all -quick -json bench-quick.json

run:
	go run ./cmd/cadicont -data ./data

cross:
	CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -trimpath -ldflags "$(LDFLAGS)" -o dist/cadicont-linux-amd64 ./cmd/cadicont
	CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -trimpath -ldflags "$(LDFLAGS)" -o dist/cadicont-linux-arm64 ./cmd/cadicont
	CGO_ENABLED=0 GOOS=darwin GOARCH=amd64 go build -trimpath -ldflags "$(LDFLAGS)" -o dist/cadicont-darwin-amd64 ./cmd/cadicont
	CGO_ENABLED=0 GOOS=darwin GOARCH=arm64 go build -trimpath -ldflags "$(LDFLAGS)" -o dist/cadicont-darwin-arm64 ./cmd/cadicont
	CGO_ENABLED=0 GOOS=windows GOARCH=amd64 go build -trimpath -ldflags "$(LDFLAGS)" -o dist/cadicont-windows-amd64.exe ./cmd/cadicont

docker:
	docker build --build-arg VERSION=$(VERSION) -t cadicont:$(VERSION) -t cadicont:latest .

compose-up:
	docker compose up -d --build

compose-down:
	docker compose down

node-test:
	cd clients/node && npm test

clean:
	rm -rf bin dist
