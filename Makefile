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
            -Wno-deprecated-declarations
CFLAGS   := -std=c11 $(OPT) -Inative

NAM_SRC  := $(wildcard $(NAM)/NAM/*.cpp) $(wildcard $(NAM)/NAM/*/*.cpp) $(wildcard $(NAM)/NAM/*/*/*.cpp)
NAM_OBJ  := $(patsubst $(NAM)/NAM/%.cpp,$(OBJDIR)/nam/%.o,$(NAM_SRC))
ENG_OBJ  := $(OBJDIR)/namb_engine.o $(OBJDIR)/miniaudio_impl.o $(OBJDIR)/t3k_mac.o
FRAMEWORKS := -framework AppKit -framework Foundation -framework Security -framework CoreAudio -framework AudioToolbox -framework AudioUnit -framework CoreFoundation

BLOOD_SRC := $(wildcard src/*.blood) package.blood

.PHONY: all lib run app cli test clean deps

all: $(APP_BIN)

deps:
	@test -d $(NAM)/NAM || git clone --depth 1 --recurse-submodules --shallow-submodules https://github.com/sdatkinson/NeuralAmpModelerCore $(NAM)
	@test -f $(MA)/miniaudio.h || git clone --depth 1 https://github.com/mackron/miniaudio $(MA)

lib: $(LIB)

$(OBJDIR)/nam/%.o: $(NAM)/NAM/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/namb_engine.o: native/namb_engine.cpp native/namb.h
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
	codesign --force --sign - --entitlements assets/namblood.entitlements "$(APP)"
	@echo "built $(APP)"

test: build/namb_cli
	$(BLOOD) test
	./build/namb_cli assets/test_di.wav build/test_out.wav $(NAM)/example_models/wavenet.nam

clean:
	rm -rf build vendor
