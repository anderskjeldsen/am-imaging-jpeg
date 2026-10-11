# place amlc.jar in this folder or change value.
AMLC=amlc.jar
CMD=java -jar $(AMLC)
# -lpp resolves am-lang-core / am-imaging / am-uix / am-jpeg from the
# sibling checkouts in the AmLang workspace instead of cloning them.
LPP=-lpp ../../..

AMIGAOS_BIN=builds/bin/amigaos
MORPHOS_BIN=builds/bin/morphos-ppc

$(AMIGAOS_BIN)/image.jpg: assets/image.jpg
	mkdir -p $(AMIGAOS_BIN)
	cp assets/image.jpg $(AMIGAOS_BIN)/image.jpg

$(MORPHOS_BIN)/image.jpg: assets/image.jpg
	mkdir -p $(MORPHOS_BIN)
	cp assets/image.jpg $(MORPHOS_BIN)/image.jpg

build: $(AMIGAOS_BIN)/image.jpg
	$(CMD) build . -bt amigaos_docker $(LPP)

build-rl: $(AMIGAOS_BIN)/image.jpg
	$(CMD) build . -bt amigaos_docker $(LPP) -rl

build-force-deps: $(AMIGAOS_BIN)/image.jpg
	$(CMD) build . -fld -bt amigaos_docker $(LPP)

build-morphos: $(MORPHOS_BIN)/image.jpg
	$(CMD) build . -bt morphos-ppc_docker $(LPP)

clean:
	$(CMD) clean . -bt amigaos_docker

MACOS_BIN=builds/bin/macos-arm

$(MACOS_BIN)/image.jpg: assets/image.jpg
	mkdir -p $(MACOS_BIN)
	cp assets/image.jpg $(MACOS_BIN)/image.jpg

# Run on the dev host (am-uix SDL2 backend; brew install sdl2 sdl2_ttf).
build-macos-arm: $(MACOS_BIN)/image.jpg
	$(CMD) build . -bt macos-arm $(LPP)

run-macos-arm: build-macos-arm
	cd $(MACOS_BIN) && ./app
