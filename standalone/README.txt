TEMPORARY (deleted at merge with cpp-port): declarations src/overlay/trash.cpp and its unit test
need from files owned by others, in the shapes those owners announced, so that the translation can
be compiled and tested before their headers land. Every declaration here is replaced by the real
header (overlay.hpp, error.hpp, log.hpp, util.hpp, sys/*.hpp) as it appears.
