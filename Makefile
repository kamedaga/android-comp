.PHONY: all check launcher
all: launcher
	bash tools/build.sh
launcher:
	bash tools/launcher.sh
check: all
	bash tools/check.sh

.PHONY: network check-network
network: launcher
	bash tools/network.sh
check-network: all network
	bash tools/check-network.sh

.PHONY: drivers system graphics android run moe
moe:
	bash tools/moe.sh
drivers:
	bash tools/drivers.sh
system:
	bash tools/system.sh
graphics: system
	bash tools/graphics.sh
android: all network drivers graphics moe
run: android
	bash tools/run.sh
