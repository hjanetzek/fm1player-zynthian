# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# FM1Player: an LV2 instrument that plays FM-1 firmware cores (*.fm1core) on Zynthian (Debian trixie, aarch64).
#   make                      fm1player.so
#   make bundle               build/fm1player.lv2/ (the .so, the two .ttl files and cores/ with the *.fm1core
#                             from ./cores, which build_cores.sh fills), the widget, its help page, LICENSE, NOTICE,
#                             SOURCES.txt (the cores' firmware sources, from firmware-sources.txt; a ./SOURCES.txt,
#                             e.g. a packager's, is copied instead)
#   make test                 a host harness: loads the .so and one core from ./cores, plays it, checks audio + screen;
#                             with a mock core: the knob ports, the panel's key / hold ports and the shm panel block,
#                             the events' timing and the Clock port (test_clock, in both Latency modes), switching
#                             the Latency mode while notes and the clock run (test_latency); the ring against host
#                             periods of 256, 1024 and 2048 frames, changing at runtime (test_ring);
#                             then every core in ./cores in turn: it boots, its screen is published, a note sounds;
#                             with cores/felucca.fm1core: the Felucca URI's parameter ports (test_params)
# LV2_INC: the directory that holds lv2/ (Debian trixie: apt install lv2-dev); CPPFLAGS, CFLAGS, LDFLAGS: as usual
CC      ?= cc
LV2_INC ?= /usr/include
CFLAGS  ?= -O2
CFLAGS  += -fPIC -fvisibility=hidden -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -I. -I$(LV2_INC)

fm1player.so: fm1player_lv2.c fm1params.h fm1core.h fm1player.map
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -shared -Wl,--version-script=fm1player.map -o $@ fm1player_lv2.c -ldl -lm -lpthread

# the measuring build (fm1burst.h, test/core_burst.c): how far each firmware's worker falls behind real time
#   make burst                fm1player-burst.so (-DFM1_BURST_STATS) and test/core_burst; see test/core_burst.c
fm1player-burst.so: fm1player_lv2.c fm1params.h fm1core.h fm1burst.h fm1player.map
	sed 's/fm1player_debug;/fm1player_debug; fm1player_burst;/' fm1player.map > fm1player-burst.map
	$(CC) $(CPPFLAGS) $(CFLAGS) -DFM1_BURST_STATS $(LDFLAGS) -shared -Wl,--version-script=fm1player-burst.map -o $@ fm1player_lv2.c -ldl -lm -lpthread
	rm -f fm1player-burst.map

burst: fm1player-burst.so test/core_burst.c fm1burst.h
	$(CC) -O2 -std=gnu99 -Wall -I. -I$(LV2_INC) -o test/core_burst test/core_burst.c -ldl -lm -lpthread

bundle: fm1player.so manifest.ttl gen_ttl.py VERSION firmware-sources.txt
	rm -rf build/fm1player.lv2 && mkdir -p build/fm1player.lv2/cores
	cp fm1player.so manifest.ttl build/fm1player.lv2/
	cp cores/*.fm1core build/fm1player.lv2/cores/
	cp widget/zynthian_widget_fm1player.py widget/zynthian_widget_fm1player_tk.py widget/zynthian_widget_fm1player.html build/fm1player.lv2/
	cp LICENSE NOTICE build/fm1player.lv2/
	python3 gen_ttl.py build/fm1player.lv2/fm1player.ttl build/fm1player.lv2/cores fm1player.so
	if [ -f SOURCES.txt ]; then cp SOURCES.txt build/fm1player.lv2/; else sh tools/firmware_sources.sh build/fm1player.lv2/SOURCES.txt; fi

test: fm1player.so test/harness.c test/test_knobs.c test/test_panel.c test/test_clock.c test/test_latency.c test/test_ring.c test/mock_core.c test/test_cores.c test/test_params.c
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/harness test/harness.c -ldl -lm
	cd test && ./harness ../fm1player.so
	$(CC) -shared -fPIC -I. -o test/mock_core.so test/mock_core.c
	$(CC) -O2 -std=gnu99 -w -I$(LV2_INC) -o test/test_knobs test/test_knobs.c -ldl
	cd test && ./test_knobs ../fm1player.so
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_panel test/test_panel.c -ldl
	cd test && ./test_panel ../fm1player.so
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_clock test/test_clock.c -ldl -lm
	cd test && ./test_clock ../fm1player.so 48000
	cd test && ./test_clock ../fm1player.so 44100 timing
	cd test && ./test_clock ../fm1player.so 48000 low
	cd test && ./test_clock ../fm1player.so 44100 timing low
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_latency test/test_latency.c -ldl -lm
	cd test && ./test_latency ../fm1player.so 48000
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_ring test/test_ring.c -ldl -lm
	cd test && ./test_ring ../fm1player.so 48000
	cd test && ./test_ring ../fm1player.so 44100
	cd test && ./test_ring ../fm1player.so 48000 low
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_cores test/test_cores.c -ldl -lm
	cd test && ./test_cores ../fm1player.so
	$(CC) -O2 -std=gnu99 -Wall -I$(LV2_INC) -o test/test_params test/test_params.c -ldl
	cd test && { ./test_params ../fm1player.so ../cores/felucca.fm1core; r=$$?; [ $$r = 0 ] || [ $$r = 77 ]; }
	cd test && { ./test_params ../fm1player.so ../cores/felucca.fm1core low; r=$$?; [ $$r = 0 ] || [ $$r = 77 ]; }

# the device panel widget against a fake shm file and the bundle's TTL (needs pytest and uniwidgets 0.2.0)
test-widget: bundle
	python3 -m pytest -q test/test_device_widget.py

clean:
	rm -f fm1player.so fm1player-burst.so test/core_burst test/harness test/test_knobs test/test_panel test/test_clock test/test_latency test/test_ring test/test_cores test/mock_core.so
	rm -rf build

.PHONY: bundle burst test test-widget clean
