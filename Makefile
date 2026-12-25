# Thin developer facade for common local test, lint, and container build entrypoints.
# Security-sensitive operations (signing, PR create/push/merge, USB flash, OTA, NVS, live E2E)
# intentionally stay on their explicit CLI/script commands so hooks and approvals remain visible.
.DEFAULT_GOAL := help

TARGET ?= esp32s3

.PHONY: help test test-all test-agent test-pr-gates lint check check-candidate check-firmware \
        build build-all precheck hooks clean

help: ## Show common local development targets
	@echo "tesla-key-esp32 — local developer facade (GNU Make 3.81+)"
	@echo ""
	@echo "Usage: make <target> [TARGET=esp32|esp32s3|esp32c3|esp32c6]"
	@echo ""
	@grep -E '^[a-zA-Z0-9_-]+:.*?## .*$$' $(MAKEFILE_LIST) | awk 'BEGIN {FS = ":.*?## "}; {printf "  %-18s %s\n", $$1, $$2}'

test: ## Run fast host logic/mock tests (no Docker)
	./scripts/run-fast-tests.sh

test-all: ## Run full host/mock/contract/browser suite (--require-all)
	./scripts/run-mock-tests.sh --require-all

test-agent: ## Run agent config, hook payload, and deploy-target tests
	./tools/agent-config/selftest.sh && python3 test/test_agent_hooks_setup.py && python3 test/test_deploy_target.py

test-pr-gates: ## Run PR-gate and ci-heal offline self-tests
	./scripts/test-pr-gates.sh

lint: ## Run quick offline repository lint and link checks
	./scripts/repo-lint.sh --quick

check: ## Run complete local verification (host, policy, BLE harness, sanitizers)
	./scripts/check-local.sh

check-candidate: ## Verify clean committed candidate and write push receipt
	./scripts/check-local.sh --candidate

check-firmware: ## Verify clean committed candidate including 4-target firmware build
	./scripts/check-local.sh --candidate --firmware

build: ## Build firmware for TARGET (default: esp32s3) in pinned ESP-IDF Docker
	./scripts/idf-docker.sh idf.py -B build set-target "$(TARGET)" build

build-all: ## Build all four required targets (esp32, s3, c3, c6) in pinned Docker
	./scripts/idf-docker.sh ./scripts/ci-build-all.sh local

precheck: ## Fast four-target firmware compile precheck
	./scripts/precheck-firmware.sh

hooks: ## Install repository Git hooks (.githooks/pre-commit, pre-push)
	./scripts/install-git-hooks.sh

clean: ## Remove local mock build and hook Python caches
	rm -rf build_mock tools/agent-hooks/__pycache__ tools/agent-config/__pycache__
