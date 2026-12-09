$(BUILD_DIR)/compiler-throughput: $(BUILD_DIR)/tests/compiler/throughput.o $(LIB)
	$(LINK) -o $@ $^ $(LDLIBS)

compiler-throughput: $(BUILD_DIR)/compiler-throughput
	@$(RUNNER) $<
