# NAM Blood: native NAM engine (C++) + Blood UI.
#
#   make            build the native engine and the app binary (build/namblood)
#   make run        build and run the app
#   make app        build build/NAM Blood.app (needed for microphone permission)
#   make cli        build the engine test tool (build/namb_cli)
#   make test       run Blood tests and an offline render through a sample model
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

OPT      := -O3 -DNDEBUG -fno-math-errno -mmacosx-version-min=15.0
CXXFLAGS := -std=c++20 -stdlib=libc++ $(OPT) -DNAM_ENABLE_A2_FAST \
            -isystem $(NAM)/Dependencies/eigen -I$(NAM)/Dependencies/nlohmann -I$(NAM) -Inative \
            -Wno-deprecated-declarations -DNAMB_ASSETS_DIR='"$(CURDIR)/assets"'
CFLAGS   := -std=c11 $(OPT) -Inative

NAM_SRC  := $(wildcard $(NAM)/NAM/*.cpp) $(wildcard $(NAM)/NAM/*/*.cpp) $(wildcard $(NAM)/NAM/*/*/*.cpp)
NAM_OBJ  := $(patsubst $(NAM)/NAM/%.cpp,$(OBJDIR)/nam/%.o,$(NAM_SRC))
ENG_OBJ  := $(OBJDIR)/namb_engine.o $(OBJDIR)/namb_link.o $(OBJDIR)/miniaudio_impl.o $(OBJDIR)/t3k_mac.o
# Signing: an Apple Development identity when this Mac has one, so every build keeps the same
# code identity and the Keychain remembers "Always Allow". Ad hoc (-) otherwise, which the
# Keychain treats as a new app on each build. Override with make SIGN_ID=...
SIGN_ID ?= $(or $(shell security find-identity -v -p codesigning 2>/dev/null | awk '/"Apple Development/ {print $$2; exit}'),-)
FRAMEWORKS := -framework AppKit -framework Foundation -framework Security -framework CoreAudio -framework AudioToolbox -framework AudioUnit -framework CoreFoundation -framework CoreMIDI

BLOOD_SRC := $(wildcard src/*.blood) package.blood

# The drum kit (assets/drums) from Karoryfer's Big Rusty Drums (CC0); needs ffmpeg.
drumkit:
	python3 -I tools/build_drumkit.py third_party/bigrusty assets/drums

.PHONY: drumkit plugin-deps plugin plugin-install plugin-test link-test all lib run app cli test clean deps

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

lib: $(LIB)

$(OBJDIR)/nam/%.o: $(NAM)/NAM/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_engine.o: native/namb_engine.cpp native/namb.h native/namb_drums.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_link.o: native/namb_link.cpp native/namb.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

# Bake in a TONE3000 publishable key with: make T3K_CLIENT_ID=t3k_pub_...
T3K_CLIENT_ID ?=
$(OBJDIR)/t3k_mac.o: native/t3k_mac.mm native/t3k.h
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -DT3K_DEFAULT_CLIENT_ID='"$(T3K_CLIENT_ID)"' -c $< -o $@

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
	$(CXX) -stdlib=libc++ -x c native/namb_cli.c -x none -Inative $(LIB) $(FRAMEWORKS) -o $@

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
	codesign --force --sign "$(SIGN_ID)" --entitlements assets/namblood.entitlements "$(APP)"
	@echo "built $(APP)"

# The plugin: CLAP, VST3 and AU (build/plugin/plugins). Needs make plugin-deps once.
plugin: $(LIB)
	@test -d third_party/clap-wrapper/src || $(MAKE) plugin-deps
	cmake -S plugin -B build/plugin -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release >/dev/null
	cmake --build build/plugin -j 10
	@mkdir -p "build/plugin/plugins/NAM Blood.component/Contents/Resources"
	cp plugin/resources/NAMBlood-icon.png "build/plugin/plugins/NAM Blood.component/Contents/Resources/"
	@for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do rm -rf "build/plugin/plugins/$$p/Contents/Resources/drums"; mkdir -p "build/plugin/plugins/$$p/Contents/Resources"; cp -R assets/drums "build/plugin/plugins/$$p/Contents/Resources/drums"; done
	@# The AU's component list comes from clap-wrapper's build helper; a relink can drop it.
	cp build/plugin/nam-blood_auv2-build-helper-output/auv2_Info.plist "build/plugin/plugins/NAM Blood.component/Contents/Info.plist"
	@for p in "NAM Blood.clap" "NAM Blood.vst3" "NAM Blood.component"; do codesign --force --sign "$(SIGN_ID)" "build/plugin/plugins/$$p"; done
	@echo "built build/plugin/plugins"

# Copies the plugins to ~/Library/Audio/Plug-Ins, where DAWs look for them.
plugin-install: plugin
	@for d in CLAP VST3 Components; do mkdir -p ~/Library/Audio/Plug-Ins/$$d; done
	rm -rf ~/Library/Audio/Plug-Ins/CLAP/"NAM Blood.clap" ~/Library/Audio/Plug-Ins/VST3/"NAM Blood.vst3" ~/Library/Audio/Plug-Ins/Components/"NAM Blood.component"
	cp -R "build/plugin/plugins/NAM Blood.clap" ~/Library/Audio/Plug-Ins/CLAP/
	cp -R "build/plugin/plugins/NAM Blood.vst3" ~/Library/Audio/Plug-Ins/VST3/
	cp -R "build/plugin/plugins/NAM Blood.component" ~/Library/Audio/Plug-Ins/Components/
	@killall -9 AudioComponentRegistrar 2>/dev/null || true
	@echo "installed; restart your DAW (or rescan plugins) to see NAM Blood"

# Loads the built .clap in a small test host: make plugin-test CAPTURE=/path/to/capture.nam
CAPTURE ?=
build/plugin/test_host: plugin/test_host.cpp
	$(CXX) -std=c++20 -O2 -Ithird_party/clap/include $< -o $@

# Both ends of the plugin link in one process: make link-test CAPTURE=/path/to/capture.nam
build/link_test: plugin/link_test.cpp $(LIB)
	$(CXX) -std=c++20 -stdlib=libc++ -O2 $< $(LIB) $(FRAMEWORKS) -o $@

link-test: build/link_test
	build/link_test "$(CAPTURE)"

plugin-test: plugin build/plugin/test_host
	@test -n "$(CAPTURE)" || (echo "give a capture: make plugin-test CAPTURE=/path/to/capture.nam" && false)
	build/plugin/test_host "build/plugin/plugins/NAM Blood.clap" "$(CAPTURE)"

test: build/namb_cli
	$(BLOOD) test
	./build/namb_cli assets/test_di.wav build/test_out.wav $(NAM)/example_models/wavenet.nam

clean:
	rm -rf build vendor
