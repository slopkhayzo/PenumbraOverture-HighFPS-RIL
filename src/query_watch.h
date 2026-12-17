#pragma once

// A limit on waiting for occlusion query results.
//
// cRenderer3D::FetchOcclusionQueries asks each query for its result until it
// is there, with no limit. Moving an OpenGL context between threads, which the
// render thread does at every load, can make a driver lose a query, and the
// game would then stand still for good (seen with the same GPU in other HPL
// games, about once per several hundred moves). Here the wait ends after a
// quarter of a second: the query keeps its last result (the brightness of a
// halo) and gets a new name.

#include <string>

namespace pofps::query_watch {

struct Hook {
    void* target;
    void* detour;
    void** original;
};

// Checks the game's code. testLoseEvery (tests only): every Nth result counts
// as lost; 0 never.
[[nodiscard]] bool Configure(int testLoseEvery) noexcept;
[[nodiscard]] Hook FetchHook() noexcept;
// Empty while nothing was ever lost.
[[nodiscard]] std::wstring ReportPart();

} // namespace pofps::query_watch
