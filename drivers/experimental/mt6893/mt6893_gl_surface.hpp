#pragma once
/* Copied from MordorMinion's port to the RK3588 (github.com/MordorMinion/ProjectMalum, 2270dbcf,
 * malum-kext/accel_surface.hpp), with other names. SPDX-License-Identifier: MIT. See THIRD_PARTY_NOTICES.md. */
/* OpenGL's window surfaces: which pictures belong to which, for mt6893_gl_surface.cpp. Checked by
 * tests/mt6893_gl_surface_test.cpp.
 *
 * SkyLight in a program opens a client for a surface of its window (kIOAccelSurface2ClientType of IOAccelSurfaceConnect.h) and
 * says its number and size. OpenGL's driver in the same program opens another for the same number, asks for the size and puts
 * the pictures there that it draws into. When OpenGL presents one, SkyLight asks for it by its place. */

#include <stdint.h>

namespace malum::mt6893_gl {

constexpr uint32_t kSurfaces = 256u, kPictures = 16u, kClients = 1024u;

struct SurfaceShape {
    uint32_t mode; /* eIOAccelSurfaceModeBits */
    uint16_t width, height;
};

/* Picture: a pointer; release(picture) is called for one that goes. The caller has a lock. */
template <typename Picture> class SurfaceTable {
  public:
    /* The client becomes one of the surface `number` of its task; it was one of none. */
    template <typename Release>
    bool join(const void *client, const void *task, uint32_t number, uint32_t mode,
              Release release) noexcept {
        leave(client, release);
        Client *entry = nullptr;
        for (Client &c : clients_)
            if (!c.client) entry = &c;
        uint32_t place = kSurfaces;
        for (uint32_t i = 0u; i < kSurfaces; ++i) {
            if (surfaces_[i].users != 0u && surfaces_[i].task == task && surfaces_[i].number == number) {
                place = i;
                break;
            }
            if (surfaces_[i].users == 0u && place == kSurfaces) place = i;
        }
        if (!client || !entry || place == kSurfaces) return false;
        Surface &surface = surfaces_[place];
        if (surface.users++ == 0u) {
            surface = {};
            surface.users = 1u;
            surface.task = task;
            surface.number = number;
        }
        if (mode != 0u) surface.shape.mode = mode;
        *entry = {client, place};
        return true;
    }
    template <typename Release> void leave(const void *client, Release release) noexcept {
        for (Client &c : clients_) {
            if (!client || c.client != client) continue;
            Surface &surface = surfaces_[c.surface];
            c = {};
            if (--surface.users != 0u) return;
            for (Picture &picture : surface.pictures) {
                if (picture) release(picture);
                picture = {};
            }
            return;
        }
    }
    bool resize(const void *client, int32_t width, int32_t height) noexcept {
        Surface *surface = of(client);
        if (!surface || width < 0 || height < 0 || width > 0x7fff || height > 0x7fff) return false;
        surface->shape.width = static_cast<uint16_t>(width);
        surface->shape.height = static_cast<uint16_t>(height);
        return true;
    }
    bool shape(const void *client, SurfaceShape &out) const noexcept {
        const Surface *surface = of(client);
        if (surface) out = surface->shape;
        return surface != nullptr;
    }
    /* The table has the picture then, and what was at that place is released. */
    template <typename Release>
    bool put(const void *client, uint32_t place, Picture picture, Release release) noexcept {
        Surface *surface = of(client);
        if (!surface || place >= kPictures) return false;
        if (surface->pictures[place]) release(surface->pictures[place]);
        surface->pictures[place] = picture;
        return true;
    }
    Picture picture(const void *client, uint64_t place) const noexcept {
        const Surface *surface = of(client);
        return surface && place < kPictures ? surface->pictures[place] : Picture{};
    }

  private:
    struct Surface {
        const void *task;
        uint32_t number, users;
        SurfaceShape shape;
        Picture pictures[kPictures];
    };
    struct Client {
        const void *client;
        uint32_t surface;
    };
    const Surface *of(const void *client) const noexcept {
        for (const Client &c : clients_)
            if (client && c.client == client) return &surfaces_[c.surface];
        return nullptr;
    }
    Surface *of(const void *client) noexcept {
        return const_cast<Surface *>(static_cast<const SurfaceTable *>(this)->of(client));
    }
    Surface surfaces_[kSurfaces]{};
    Client clients_[kClients]{};
};

} // namespace malum::mt6893_gl
