##@ Static analysis
.PHONY: analyzer tidy script-lint static-check

analyzer: ## Run GCC path and signal-handler checks (ANALYZER_WERROR=1 for strict mode)
	@tools/check/static_analysis.sh analyzer

tidy: ## Run clang-tidy on C23 sources using build/tidy/compile_commands.json
	@tools/check/static_analysis.sh tidy

script-lint: ## Lint shell and Python scripts with ShellCheck and Ruff when available
	@tools/check/static_analysis.sh script-lint

static-check: analyzer tidy script-lint ## Run all static analysis and script lint checks
