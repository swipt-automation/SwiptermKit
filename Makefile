.PHONY: all resolve_release release_guest release_build release_upload release clean fmt lint

all:
	go run -trimpath ./internal/cmd/build_libswipterm $(if $(SDK),-sdk=$(SDK))

resolve_release:
	@go run -trimpath ./internal/cmd/release resolve "$$VERSION"

release_guest release_build release_upload:
	bash internal/cmd/release/publish.sh $@

release: release_build
	$(MAKE) --no-print-directory release_upload

clean:
	rm -rf build Frameworks Guest/build

fmt:
	golangci-lint fmt
	git ls-files 'Darwin/*.[chm]' | xargs xcrun clang-format -i

lint:
	GOOS=darwin golangci-lint run ./...
	GOOS=ios CGO_ENABLED=1 golangci-lint run ./...
