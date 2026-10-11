# place amlc.jar in this folder or change value.
AMLC:=amlc.jar
CMD=java -jar $(AMLC)
# Resolve am-lang-core / am-imaging from the sibling checkouts instead of
# cloning them from github.
LPP=-lpp ..

build-macos-arm:
	$(CMD) build . -bt macos-arm $(LPP) -ll5 -maxOneError

build-linux-x64:
	$(CMD) build . -bt linux-x64 $(LPP) -ll5 -maxOneError

build-amigaos:
	$(CMD) build . -bt amigaos_docker $(LPP) -ll5 -maxOneError

build-morphos:
	$(CMD) build . -bt morphos-ppc_docker $(LPP) -ll5 -maxOneError

docs:
	$(CMD) docs . -bt macos-arm $(LPP)

deps: # force load dependencies
	$(CMD) deps . -fld $(LPP)

clean:
	$(CMD) clean . -bt macos-arm
	$(CMD) clean . -bt amigaos_docker
