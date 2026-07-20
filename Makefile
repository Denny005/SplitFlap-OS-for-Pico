.PHONY: all build flash clean

all: build flash

build:
	@mkdir -p build
	@cd build && cmake -DPICO_BOARD=pico2_w .. && make -j$(shell nproc)

flash:
	@echo "Looking for a connected Pico..."
	@PICO_PATH=$$(find /run/media/$(USER)/ -maxdepth 1 -type d \( -name "RP2350" -o -name "RPI-RP2" \) 2>/dev/null | head -n 1); \
	if [ -n "$$PICO_PATH" ]; then \
		echo "Found drive at: $$PICO_PATH"; \
		cp build/main.uf2 "$$PICO_PATH/main.uf2"; \
		echo "Done! The Pico will boot the new program."; \
	else \
		echo "ERROR: Pico drive not found. Did you plug it in while holding the BOOTSEL button?"; \
	fi

clean:
	@rm -rf build
	@echo "Build directory removed."
