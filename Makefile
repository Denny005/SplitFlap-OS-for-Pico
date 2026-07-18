.PHONY: all build flash clean

all: build flash

build:
	@mkdir -p build
	@cd build && cmake -DPICO_BOARD=pico2_w .. && make -j$(shell nproc)

flash:
	@echo "Hledam pripojene Pico..."
	@PICO_PATH=$$(find /run/media/$(USER)/ -maxdepth 1 -type d \( -name "RP2350" -o -name "RPI-RP2" \) 2>/dev/null | head -n 1); \
	if [ -n "$$PICO_PATH" ]; then \
		echo "Nalezen disk na: $$PICO_PATH"; \
		cp build/main.uf2 "$$PICO_PATH/main.uf2"; \
		echo "Hotovo! Pico nabootuje novy program."; \
	else \
		echo "CHYBA: Disk Pica nenalezen. Nezapomnel jsi ho pripojit se stisknutym tlacitkem BOOTSEL?"; \
	fi

clean:
	@rm -rf build
	@echo "Build adresar smazan."
