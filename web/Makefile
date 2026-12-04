# Browser build of the sequencer engine + App layer, with Emscripten.
#
# Prereq (one-time):  brew install emscripten
#
#   make -C web            # builds web/dist/sequencer.mjs + sequencer.wasm
#   make -C web install    # copies them into the portfolio site (OUT_DIR)
#
# The output is an ES module factory: `const mod = await createSequencer()`,
# then mod._seq_init(now), mod._seq_tick(now), mod._seq_draw() and friends
# (see web/main.cpp). No threads, no filesystem.

CXX      = em++
CXXFLAGS = -std=c++17 -O2 -Wall -Wno-unused-parameter -I..
SRCS     = main.cpp ../App.cpp ../Voice.cpp ../Sequencer.cpp ../Menu.cpp
HDRS     = $(wildcard ../*.h)

EXPORTS  = _seq_init,_seq_tick,_seq_draw,_seq_oled,_seq_button,_seq_voice_count,\
           _seq_voice_dac,_seq_voice_trig,_seq_voice_glide_ms,_seq_active_voice,_seq_running
LDFLAGS  = -sMODULARIZE=1 -sEXPORT_ES6=1 -sEXPORT_NAME=createSequencer \
           -sENVIRONMENT=web -sFILESYSTEM=0 -sALLOW_MEMORY_GROWTH=0 \
           -sEXPORTED_FUNCTIONS=$(subst $() ,,$(EXPORTS)) \
           -sEXPORTED_RUNTIME_METHODS=HEAPU8

OUT_DIR ?= $(HOME)/dev/projects/portfolio/portfolio-website/public/synth/pico-sequencer

all: dist/sequencer.mjs

dist/sequencer.mjs: $(SRCS) $(HDRS)
	@mkdir -p dist
	$(CXX) $(CXXFLAGS) $(SRCS) $(LDFLAGS) -o $@

install: dist/sequencer.mjs
	@mkdir -p $(OUT_DIR)
	cp dist/sequencer.mjs dist/sequencer.wasm $(OUT_DIR)/

clean:
	rm -rf dist

.PHONY: all install clean
