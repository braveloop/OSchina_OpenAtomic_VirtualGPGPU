PYTHON ?= python3
UNIT ?=
STAGE ?=
PROFILE ?= development
DEVICES ?=

.PHONY: build run run-implemented run-all final qwen-perf formal
build:
	$(PYTHON) build.py $(if $(UNIT),--unit $(UNIT),) $(if $(STAGE),--stage $(STAGE),) --profile $(PROFILE)
run:
	$(PYTHON) run.py $(if $(UNIT),--unit $(UNIT),) $(if $(STAGE),--stage $(STAGE),) --profile $(PROFILE) $(if $(DEVICES),--devices $(DEVICES),)
run-implemented:
	$(PYTHON) run.py --implemented --profile $(PROFILE)
run-all:
	$(PYTHON) run.py --all --profile $(PROFILE)
final:
	$(PYTHON) run.py --final --profile $(PROFILE)
qwen-perf:
	$(PYTHON) real_model_gate.py --mode performance --devices $(DEVICES)
formal:
	$(if $(strip $(DEVICES)),RVOSGPGPU_DEVICE_COUNT="$(DEVICES)" ,)../../rvosgpgpu.sh all
