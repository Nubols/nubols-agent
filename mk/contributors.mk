# LLVM tooling is opt-in for contributors, never a runtime/build prerequisite.
.PHONY: format format-check compilation-database lint contributor-test-objects
format:
	python3 scripts/contributor-tools.py format
format-check:
	python3 scripts/contributor-tools.py format-check
compilation-database: $(OBJ_DIR)/generated/configurer_profile.hpp $(OBJ_DIR)/generated/default_profile.hpp $(OBJ_DIR)/generated/bundled_documentation.hpp $(OBJ_DIR)/generated/build_version.hpp $(OBJ_DIR)/generated/model_registry_snapshot.hpp
	python3 scripts/contributor-tools.py database
lint: $(OBJ_DIR)/generated/configurer_profile.hpp $(OBJ_DIR)/generated/default_profile.hpp $(OBJ_DIR)/generated/bundled_documentation.hpp $(OBJ_DIR)/generated/build_version.hpp $(OBJ_DIR)/generated/model_registry_snapshot.hpp
	python3 scripts/contributor-tools.py lint $(LINT_FILES)
contributor-test-objects: $(TEST_OBJS)
