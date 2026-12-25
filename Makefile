# fkcpp-tools — viewers and tools built on the fkcpp libraries.
#
# FKCPP_REPO points at the fkcpp checkout whose build/ provides the shared
# libraries. Headers need BOTH trees, exactly like fkcpp's own build: the
# source include/ (the .hpp surface) and build/include (the generated io
# event headers, staged from their .h.template by configure). The rpath
# bakes the library location in, so binaries run without LD_LIBRARY_PATH.

FKCPP_REPO ?= ../../fkcpp/repo

CXX = g++
CXXFLAGS = -std=c++2b -Wall -Wextra -Werror -O2 \
  -I$(FKCPP_REPO)/include -I$(FKCPP_REPO)/build/include
LD_FLAGS = -L$(FKCPP_REPO)/build \
  -lfkcpp-wm -lfkcpp-term -lfkcpp-io -licuuc -licudata \
  -Wl,-rpath,$(abspath $(FKCPP_REPO)/build)

all: bin/text_viewer bin/dview

bin/text_viewer: src/text_viewer.cpp | bin
	$(CXX) $(CXXFLAGS) -o $@ $< $(LD_FLAGS)

bin/dview: src/dview.cpp | bin
	$(CXX) $(CXXFLAGS) -o $@ $< -L../../fkcpp/repo/build -lfkcpp-lsp $(LD_FLAGS)

install: all
	install -d $(DESTDIR)/usr/local/bin
	install -m 755 bin/dview $(DESTDIR)/usr/local/bin/dview
	install -m 755 bin/text_viewer $(DESTDIR)/usr/local/bin/text_viewer
	@echo "Installed dview and text_viewer to $(DESTDIR)/usr/local/bin"

uninstall:
	rm -f $(DESTDIR)/usr/local/bin/dview
	rm -f $(DESTDIR)/usr/local/bin/text_viewer
	@echo "Uninstalled dview and text_viewer from $(DESTDIR)/usr/local/bin"

bin:
	mkdir -p bin

clean:
	rm -r bin

.PHONY: all install uninstall clean
