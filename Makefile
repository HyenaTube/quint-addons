# Builds the addons in Ubuntu with clang 18 (README.md).   make     -> build/store/ID/, ready for tools/qnt.mjs
BUILD ?= $(CURDIR)/build
RUST := spotify ytmusic radio cast
ADDONS := subsonic gta6 $(RUST)
GTA := addons/gta6/radio305

all: $(patsubst %,$(BUILD)/store/%/addon.json,$(ADDONS))
$(BUILD)/store/subsonic/addon.elf: $(wildcard addons/subsonic/* addons/common/* core/*)
	mkdir -p $(@D)
	$(PS5_PAYLOAD_SDK)/bin/prospero-clang++ -std=c++20 -Wall -Wextra -Wshadow -Wconversion -Werror -O2 -s core/json.cpp addons/subsonic/subsonic.cpp -o $@
$(patsubst %,$(BUILD)/store/%/addon.elf,$(RUST)): $(BUILD)/store/%/addon.elf: $(shell find addons core -type f)
	mkdir -p $(@D)
	bash addons/rust/build.sh ps5 $* $@
$(BUILD)/store/gta6/addon.elf: $(shell find addons core -type f)
	mkdir -p $(@D) $(BUILD)/gta6 && rm -f $(BUILD)/gta6/*.o
	printf '%s\n' $(GTA)/*/*.cpp | xargs -P 4 -I{} sh -c '$(PS5_PAYLOAD_SDK)/bin/prospero-clang++ -std=c++20 -O2 -Wall -Wextra -DSR_PS5 -c {} -o $(BUILD)/gta6/$$(basename {} .cpp).o'
	MORE="-DSR_PS5 -Wa,-I$(CURDIR) $$(echo $(BUILD)/gta6/*.o)" bash addons/rust/build.sh ps5 gta6 $@
$(BUILD)/store/%/addon.json: $(BUILD)/store/%/addon.elf tools/addons.json
	cp addons/icons/$*.png $(@D)/icon.png
	python3 -I -c 'import json,sys; json.dump(dict(json.load(open("tools/addons.json"))[sys.argv[1]], id=sys.argv[1], author="Quint"), open(sys.argv[2], "w"))' $* $@
# Not in "all": it needs the video libraries first (addons/pip/build.sh).
pip: $(BUILD)/store/pip/addon.json
$(BUILD)/store/pip/addon.elf: $(shell find addons/pip addons/common core console -type f)
	mkdir -p $(@D)
	bash addons/pip/build.sh ps5 $@
.SECONDARY:
.PHONY: all pip
