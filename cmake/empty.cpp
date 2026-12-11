// Placeholder TU for the ovl library.
//
// The library must exist even before the first translation lands, and a static
// library needs at least one source file. CMakeLists.txt uses this file only
// while src/**/*.cpp is empty; as soon as a real source appears the placeholder
// is dropped from the build.

namespace ovl::placeholder {
int empty_tu = 0;
}
