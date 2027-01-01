.PHONY: all check launcher
all: launcher
	bash tools/build.sh
launcher:
	bash tools/launcher.sh
check: all moe
	bash tools/check.sh

.PHONY: network check-network check-netstack
network: launcher
	bash tools/network.sh
check-netstack:
	bash tools/check-netstack.sh
check-network: all network
	bash tools/check-network.sh

.PHONY: drivers system graphics android run moe check-gpu
check-gpu: all drivers moe
	bash tools/check-gpu.sh
moe:
	bash tools/moe.sh
drivers:
	bash tools/drivers.sh
system:
	bash tools/system.sh
graphics: system
	bash tools/graphics.sh
android: all network drivers graphics moe
ifneq ($(ANDROID_STORAGE),ram)
android: storage
endif
run: android
	bash tools/run.sh

.PHONY: storage check-storage
storage:
	bash tools/storage.sh
check-storage: all
	bash tools/storage.sh check
