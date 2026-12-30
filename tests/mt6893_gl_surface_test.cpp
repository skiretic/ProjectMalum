/* Checks drivers/experimental/mt6893/mt6893_gl_surface.hpp. Copied from MordorMinion/ProjectMalum, 2270dbcf
 * (tests/accel_surface_driver.cpp), with other names. SPDX-License-Identifier: MIT. See THIRD_PARTY_NOTICES.md. */
#include "mt6893_gl_surface.hpp"

#include <cstdio>
#include <memory>

using malum::mt6893_gl::kClients;
using malum::mt6893_gl::kPictures;
using malum::mt6893_gl::kSurfaces;
using malum::mt6893_gl::SurfaceShape;
using malum::mt6893_gl::SurfaceTable;

namespace {

int g_fails = 0, g_released = 0;
void check(bool ok, const char *what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_fails;
}
const auto release = [](int *) { ++g_released; };

} // namespace

int main() {
    const auto table = std::make_unique<SurfaceTable<int *>>();
    char who[kClients + 1], task[2];
    int picture[3];
    SurfaceShape shape{};

    check(!table->shape(&who[0], shape) && !table->resize(&who[0], 1, 1), "a client of no surface has none");
    check(!table->join(nullptr, &task[0], 5u, 4u, release), "nobody joins nothing");
    check(table->join(&who[0], &task[0], 5u, 0x4024u, release) && table->resize(&who[0], 640, 360),
          "the first client");
    check(table->join(&who[1], &task[0], 5u, 0u, release), "the driver joins the same one");
    check(table->shape(&who[1], shape) && shape.width == 640u && shape.height == 360u &&
              shape.mode == 0x4024u,
          "and learns its size and mode");
    check(table->join(&who[2], &task[1], 5u, 4u, release) && table->shape(&who[2], shape) &&
              shape.width == 0u,
          "the same number in another task is another surface");

    check(table->put(&who[1], 0u, &picture[0], release) && table->put(&who[1], 1u, &picture[1], release),
          "the driver puts pictures");
    check(table->picture(&who[0], 1u) == &picture[1] && !table->picture(&who[2], 1u),
          "only its own task finds them");
    check(!table->put(&who[1], kPictures, &picture[2], release) && !table->picture(&who[0], 1ULL << 32),
          "places that there are not");
    check(table->put(&who[1], 0u, &picture[2], release) && g_released == 1,
          "another picture at a place releases the old one");
    check(!table->resize(&who[0], -1, 5) && !table->resize(&who[0], 5, 0x8000), "sizes that there are not");

    table->leave(&who[1], release);
    check(g_released == 1 && table->picture(&who[0], 0u) == &picture[2],
          "pictures stay while a client is there");
    table->leave(&who[0], release);
    check(g_released == 3 && !table->picture(&who[0], 0u), "and go with the last one");
    table->leave(&who[0], release);
    check(g_released == 3, "leaving twice does nothing");
    check(table->join(&who[0], &task[0], 5u, 4u, release) && table->shape(&who[0], shape) &&
              shape.width == 0u && !table->picture(&who[0], 0u),
          "a new surface of that number is empty");
    check(table->join(&who[0], &task[0], 6u, 4u, release) && !table->join(nullptr, &task[0], 6u, 4u, release),
          "a client can go to another surface");

    unsigned joined = 0u;
    for (uint32_t i = 3u; i <= kSurfaces; ++i)
        joined += table->join(&who[i], &task[0], 100u + i, 4u, release);
    check(joined == kSurfaces - 2u, "as many surfaces as there is room for");
    check(!table->join(&who[kClients], &task[0], 99u, 4u, release), "and no more");
    return g_fails != 0;
}
