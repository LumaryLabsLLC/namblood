# NAM Blood: native NAM engine (C++) + Blood UI.
#
#   make            build the native engine and the app binary (build/namblood)
#   make run        build and run the app
#   make app        build build/NAM Blood.app (needed for microphone permission)
#   make cli        build the engine test tool (build/namb_cli)
#   make test       run Blood tests and an offline render through a sample model
#   make release    signed, notarized app and plugins, published as a GitHub release
#                   (tools/release.sh; DRY_RUN=1 builds and notarizes without publishing)
#   make clean

BLOOD    ?= $(HOME)/.blood/bin/blood
CXX      ?= clang++
CC       ?= clang
NAM      := third_party/NeuralAmpModelerCore
MA       := third_party/miniaudio
OBJDIR   := build/obj
LIBDIR   := vendor/lib
LIB      := $(LIBDIR)/libnamb.a
APP_BIN  := build/namblood
APP      := build/NAM Blood.app

UNAME    := $(shell uname -s)
ifeq ($(UNAME),Darwin)
  OPT      := -O3 -DNDEBUG -fno-math-errno -mmacosx-version-min=15.0
  STDLIB   := -stdlib=libc++
  T3K_PLAT := $(OBJDIR)/t3k_plat_mac.o
else
  # Linux: the same CPUs as Blood itself, x86-64-v3 (AVX2) or Armv8.2 with dot products (tuned
  # for the Raspberry Pi 5's Cortex-A76); libstdc++; -fPIC so the plugin can use the library.
  ifneq ($(filter aarch64 arm64,$(shell uname -m)),)
    CPU    := -march=armv8.2-a+dotprod -mtune=cortex-a76
  else
    CPU    := -march=x86-64-v3
  endif
  OPT      := -O3 -DNDEBUG -fno-math-errno $(CPU) -fPIC
  STDLIB   :=
  IMG_LIBS := vendor/lib/libnamb_jpeg.a vendor/lib/libnamb_png.a
  T3K_PLAT := $(OBJDIR)/t3k_plat_linux.o
endif
CXXFLAGS := -std=c++20 $(STDLIB) $(OPT) -DNAM_ENABLE_A2_FAST \
            -isystem $(NAM)/Dependencies/eigen -I$(NAM)/Dependencies/nlohmann -I$(NAM) -Inative \
            -Wno-deprecated-declarations -DNAMB_ASSETS_DIR='"$(CURDIR)/assets"'
CFLAGS   := -std=c11 $(OPT) -Inative

NAM_SRC  := $(wildcard $(NAM)/NAM/*.cpp) $(wildcard $(NAM)/NAM/*/*.cpp) $(wildcard $(NAM)/NAM/*/*/*.cpp)
NAM_OBJ  := $(patsubst $(NAM)/NAM/%.cpp,$(OBJDIR)/nam/%.o,$(NAM_SRC))
ENG_OBJ  := $(OBJDIR)/namb_engine.o $(OBJDIR)/namb_dialog.o $(OBJDIR)/namb_update.o $(OBJDIR)/namb_link.o $(OBJDIR)/miniaudio_impl.o $(OBJDIR)/t3k.o $(T3K_PLAT)
# Signing: an Apple Development identity when this Mac has one, so every build keeps the same
# code identity and the Keychain remembers "Always Allow". Ad hoc (-) otherwise, which the
# Keychain treats as a new app on each build. Override with make SIGN_ID=...
SIGN_ID ?= $(or $(shell security find-identity -v -p codesigning 2>/dev/null | awk '/"Apple Development/ {print $$2; exit}'),-)
# Extra codesign flags; a release adds the hardened runtime and a secure timestamp.
SIGN_FLAGS ?=
ifeq ($(UNAME),Darwin)
  FRAMEWORKS := -framework AppKit -framework Foundation -framework Security -framework CoreAudio -framework AudioToolbox -framework AudioUnit -framework CoreFoundation -framework CoreMIDI
else
  # What a C program linking libnamb.a needs on Linux (the CLI).
  FRAMEWORKS := $(IMG_LIBS) $(shell pkg-config --libs libsecret-1 libcurl 2>/dev/null) -lcrypto -lasound -lz -lm -ldl -pthread
endif

BLOOD_SRC := $(wildcard src/*.blood) package.blood

# The drum kit (assets/drums) from Karoryfer's Big Rusty Drums (CC0); needs ffmpeg.
drumkit:
	python3 -I tools/build_drumkit.py third_party/bigrusty assets/drums

# The pedal designer's riffs (assets/riffs) from single notes of a guitar, a bass and two pianos
# (whose, and their licenses: assets/riffs/LICENSE.txt): fetches about 65 MB of them the first time; needs ffmpeg.
riffs:
	python3 -I tools/build_riffs.py third_party/riffs assets/riffs

release:
	sh tools/release.sh

.PHONY: synth-test circuit-test release drumkit riffs plugin-deps plugin plugin-install plugin-test plugin-validate link-test all lib run app cli test clean deps

all: $(APP_BIN)

deps:
	@test -d $(NAM)/NAM || git clone --depth 1 --recurse-submodules --shallow-submodules https://github.com/sdatkinson/NeuralAmpModelerCore $(NAM)
	@test -f $(MA)/miniaudio.h || git clone --depth 1 https://github.com/mackron/miniaudio $(MA)

# The plugin SDKs (make plugin): CLAP, and clap-wrapper with the VST3 and AU SDK versions it is
# tested against.
plugin-deps:
	@test -d third_party/clap/include || git clone --depth 1 --branch 1.2.11 https://github.com/free-audio/clap third_party/clap
	@test -d third_party/clap-helpers/include || git clone --depth 1 https://github.com/free-audio/clap-helpers third_party/clap-helpers
	@test -d third_party/clap-wrapper/src || git clone --depth 1 --branch v0.18.0 https://github.com/free-audio/clap-wrapper third_party/clap-wrapper
	@test -d third_party/vst3sdk/pluginterfaces || (git clone --depth 1 --branch v3.8.0_build_66 https://github.com/steinbergmedia/vst3sdk third_party/vst3sdk && cd third_party/vst3sdk && git submodule update --init --depth 1 base pluginterfaces public.sdk cmake)
	@test -d third_party/AudioUnitSDK/include || git clone --depth 1 --branch AudioUnitSDK-1.1.0 https://github.com/apple/AudioUnitSDK third_party/AudioUnitSDK

lib: $(LIB) $(IMG_LIBS)

# On Linux the photo decoders are linked in statically: distributions name libjpeg differently
# (libjpeg.so.8 on Debian and Arch, libjpeg.so.62 on Fedora), so a shared link would not start
# everywhere. They are copied under their own names so the linker cannot pick the .so instead.
vendor/lib/libnamb_jpeg.a:
	@mkdir -p vendor/lib
	cp "$$(pkg-config --variable=libdir libjpeg)/libjpeg.a" $@

vendor/lib/libnamb_png.a:
	@mkdir -p vendor/lib
	cp "$$(pkg-config --variable=libdir libpng16)/libpng16.a" $@

$(OBJDIR)/nam/%.o: $(NAM)/NAM/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_engine.o: native/namb_engine.cpp native/namb.h native/namb_drums.h native/namb_synth.h native/namb_paths.h native/namb_logo.h native/namb_circuit.h native/namb_pedals.h native/namb_scope.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_dialog.o: native/namb_dialog.cpp native/namb.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_update.o: native/namb_update.cpp native/namb.h native/namb_paths.h native/namb_sha256.h native/namb_update_key.h native/t3k_plat.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_link.o: native/namb_link.cpp native/namb.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Bake in a TONE3000 publishable key with: make T3K_CLIENT_ID=t3k_pub_...
T3K_CLIENT_ID ?=
$(OBJDIR)/t3k.o: native/t3k.cpp native/t3k.h native/t3k_plat.h native/namb_paths.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -DT3K_DEFAULT_CLIENT_ID='"$(T3K_CLIENT_ID)"' -c $< -o $@

$(OBJDIR)/t3k_plat_mac.o: native/t3k_plat_mac.mm native/t3k_plat.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

$(OBJDIR)/t3k_plat_linux.o: native/t3k_plat_linux.cpp native/t3k_plat.h native/namb_paths.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(shell pkg-config --cflags libsecret-1 libcurl) -c $< -o $@

$(OBJDIR)/miniaudio_impl.o: native/miniaudio_impl.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(LIB): $(NAM_OBJ) $(ENG_OBJ)
	@mkdir -p $(LIBDIR)
	rm -f $@ $(OBJDIR)/namb_all.o
	# One prelinked object, so NAM's self-registering architectures (static
	# initializers) come along whenever the engine is linked.
	ld -r -o $(OBJDIR)/namb_all.o $^
	ar rcs $@ $(OBJDIR)/namb_all.o

cli: build/namb_cli
build/namb_cli: native/namb_cli.c $(LIB)
	$(CXX) $(STDLIB) -x c native/namb_cli.c -x none -Inative $(LIB) $(FRAMEWORKS) -o $@

$(APP_BIN): $(LIB) $(BLOOD_SRC)
	@mkdir -p build
	$(BLOOD) build namblood.main -o $@

run: $(APP_BIN)
	./$(APP_BIN)

app: $(APP_BIN)
	rm -rf "$(APP)"
	mkdir -p "$(APP)/Contents/MacOS" "$(APP)/Contents/Resources"
	cp assets/Info.plist "$(APP)/Contents/Info.plist"
	cp $(APP_BIN) "$(APP)/Contents/MacOS/namblood"
	cp icon/NAM-Blood-icon.icns "$(APP)/Contents/Resources/NAMBlood.icns"
	cp icon/NAM-Blood-icon.png "$(APP)/Contents/Resources/NAMBlood-icon.png"
	cp -R assets/drums "$(APP)/Contents/Resources/drums"
	cp -R assets/riffs "$(APP)/Contents/Resources/riffs"
	codesign --force $(SIGN_FLAGS) --sign "$(SIGN_ID)" --entitlements assets/namblood.entitlements "$(APP)"
	@echo "built $(APP)"

# The plugins (build/plugin/plugins): CLAP, VST3 and on macOS AU, each with the effect and the
# synth. Needs make plugin-deps once.
PLUGDIR := build/plugin/plugins
plugin: lib
	@test -d third_party/clap-wrapper/src || $(MAKE) plugin-deps
	cmake -S plugin -B build/plugin -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=$(CXX) -DCMAKE_C_COMPILER=$(CC) >/dev/null
	cmake --build build/plugin -j 10
ifeq ($(UNAME),Darwin)
	@mkdir -p "$(PLUGDIR)/NAM Blood.component/Contents/Resources"
	cp plugin/resources/NAMBlood-icon.png "$(PLUGDIR)/NAM Blood.component/Contents/Resources/"
	@for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do mkdir -p "$(PLUGDIR)/$$p/Contents/Resources"; for a in drums riffs; do rm -rf "$(PLUGDIR)/$$p/Contents/Resources/$$a"; cp -R assets/$$a "$(PLUGDIR)/$$p/Contents/Resources/$$a"; done; done
	@# The AU's component list comes from clap-wrapper's build helper; a relink can drop it.
	cp build/plugin/nam-blood_auv2-build-helper-output/auv2_Info.plist "$(PLUGDIR)/NAM Blood.component/Contents/Info.plist"
	@for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do codesign --force $(SIGN_FLAGS) --sign "$(SIGN_ID)" "$(PLUGDIR)/$$p"; done
else
	@# A CLAP is one file on Linux: it goes in a folder of its own, with its sounds beside it.
	@mkdir -p "$(PLUGDIR)/CLAP/NAM Blood" "$(PLUGDIR)/NAM Blood.vst3/Contents/Resources"
	cp "$(PLUGDIR)/NAM Blood.clap" "$(PLUGDIR)/CLAP/NAM Blood/NAM Blood.clap"
	@for d in "$(PLUGDIR)/CLAP/NAM Blood" "$(PLUGDIR)/NAM Blood.vst3/Contents/Resources"; do rm -rf "$$d/drums" "$$d/riffs"; cp -R assets/drums assets/riffs plugin/resources/NAMBlood-icon.png "$$d/"; done
endif
	@echo "built $(PLUGDIR)"

# Copies the plugins to where DAWs look for them.
plugin-install: plugin
ifeq ($(UNAME),Darwin)
	@for d in CLAP VST3 Components; do mkdir -p ~/Library/Audio/Plug-Ins/$$d; done
	rm -rf ~/Library/Audio/Plug-Ins/CLAP/"NAM Blood.clap" ~/Library/Audio/Plug-Ins/VST3/"NAM Blood.vst3" ~/Library/Audio/Plug-Ins/Components/"NAM Blood.component"
	cp -R "$(PLUGDIR)/NAM Blood.clap" ~/Library/Audio/Plug-Ins/CLAP/
	cp -R "$(PLUGDIR)/NAM Blood.vst3" ~/Library/Audio/Plug-Ins/VST3/
	cp -R "$(PLUGDIR)/NAM Blood.component" ~/Library/Audio/Plug-Ins/Components/
	@killall -9 AudioComponentRegistrar 2>/dev/null || true
else
	@mkdir -p ~/.clap ~/.vst3
	rm -rf ~/.clap/"NAM Blood" ~/.vst3/"NAM Blood.vst3"
	cp -R "$(PLUGDIR)/CLAP/NAM Blood" ~/.clap/
	cp -R "$(PLUGDIR)/NAM Blood.vst3" ~/.vst3/
endif
	@echo "installed; restart your DAW (or rescan plugins) to see NAM Blood"

# Loads the built .clap in a small test host: make plugin-test CAPTURE=/path/to/capture.nam
CAPTURE ?=
ifeq ($(UNAME),Darwin)
CLAP_BUILT := $(PLUGDIR)/NAM Blood.clap
else
CLAP_BUILT := $(PLUGDIR)/CLAP/NAM Blood/NAM Blood.clap
endif
build/plugin/test_host: plugin/test_host.cpp plugin/test_sys.h native/namb.h
	$(CXX) -std=c++20 -O2 -Ithird_party/clap/include $< -o $@ $(if $(filter Linux,$(UNAME)),-ldl)

# Both ends of the plugin link in one process: make link-test CAPTURE=/path/to/capture.nam
build/link_test: plugin/link_test.cpp plugin/test_sys.h $(LIB)
	$(CXX) -std=c++20 $(STDLIB) -O2 $< $(LIB) $(FRAMEWORKS) -o $@

link-test: build/link_test
	build/link_test "$(CAPTURE)"

# Steinberg's own check of the VST3, both plugins in it: make plugin-validate
build/validator/bin/Release/validator:
	cmake -S third_party/vst3sdk -B build/validator -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=$(CXX) -DCMAKE_C_COMPILER=$(CC) -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
	  -DSMTG_ENABLE_VSTGUI_SUPPORT=OFF -DSMTG_ENABLE_VST3_PLUGIN_EXAMPLES=OFF -DSMTG_ENABLE_VST3_HOSTING_EXAMPLES=ON -DSMTG_RUN_VST_VALIDATOR=OFF >/dev/null
	cmake --build build/validator -j 10 --target validator

plugin-validate: plugin build/validator/bin/Release/validator
	build/validator/bin/Release/validator "$(PLUGDIR)/NAM Blood.vst3"

plugin-test: plugin build/plugin/test_host
	@test -n "$(CAPTURE)" || (echo "give a capture: make plugin-test CAPTURE=/path/to/capture.nam" && false)
	build/plugin/test_host "$(CLAP_BUILT)" "$(CAPTURE)"

# The pedal circuit engine: against theory, and with circuits wired at random.
build/circuit_test: native/circuit_test.cpp native/namb_circuit.h native/namb_pedals.h
	@mkdir -p build
	$(CXX) -std=c++20 $(STDLIB) $(OPT) -fno-math-errno $< -o $@

build/pedal_test: native/pedal_test.cpp $(LIB)
	$(CXX) -std=c++20 $(STDLIB) -O2 -Inative $< $(LIB) $(FRAMEWORKS) -o $@

build/synth_test: native/synth_test.cpp native/namb_synth.h
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $< -o $@

build/synth_rig_test: native/synth_rig_test.cpp $(LIB)
	$(CXX) -std=c++20 $(STDLIB) -O2 $< $(LIB) $(FRAMEWORKS) -o $@

# The looping synth: its sounds and timing on their own, then in the whole engine.
synth-test: build/synth_test build/synth_rig_test
	./build/synth_test
	@rm -rf build/synth_home && mkdir -p build/synth_home
	HOME=$(CURDIR)/build/synth_home ./build/synth_rig_test

circuit-test: build/circuit_test build/pedal_test
	./build/circuit_test
	./build/circuit_test random 8
	rm -rf build/test_home && mkdir -p build/test_home
	cd build/test_home && HOME="$$PWD" ../pedal_test

test: build/namb_cli circuit-test
	$(BLOOD) test
	./build/namb_cli assets/test_di.wav build/test_out.wav $(NAM)/example_models/wavenet.nam

clean:
	rm -rf build vendor
