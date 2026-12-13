$(BUILD_DIR)/compiler-throughput: $(BUILD_DIR)/tests/compiler/throughput.o $(LIB)
	$(LINK) -o $@ $^ $(LDLIBS)

##@ Cross & Workloads
compiler-throughput: $(BUILD_DIR)/compiler-throughput ## Measure deterministic parallel compilation
	@$(RUNNER) $<
