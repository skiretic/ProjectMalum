// SPDX-License-Identifier: MIT
/* Host test: the labels on the cpu nodes, against a made-up registry. */
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "mt6893_cpu_labels.cpp"
#include "vma2_kpi.hpp"

using Bytes = std::vector<unsigned char>;
struct Node {
    std::map<std::string, Bytes> data;
    std::map<std::string, uint64_t> numbers;
};
static std::map<std::string, Node> g_nodes;
static std::map<std::string, int> g_args;
static int g_held = 0; /* references that nobody has given back */
static bool g_plane = true;

extern "C" {
int kpi_PE_parse_boot_argn(const char *name, void *out, int) {
    const auto a = g_args.find(name);
    if (a == g_args.end()) return 0;
    std::memcpy(out, &a->second, sizeof(int));
    return 1;
}
const malum::IORegistryPlane *kpi_IORegistryEntry_getPlane(const char *) {
    return g_plane ? reinterpret_cast<const malum::IORegistryPlane *>(&g_plane) : nullptr;
}
malum::IORegistryEntry *kpi_IORegistryEntry_fromPath(const char *path, const malum::IORegistryPlane *, char *, int *,
                                                     malum::IORegistryEntry *) {
    const auto n = g_nodes.find(path);
    if (n == g_nodes.end()) return nullptr;
    ++g_held;
    return reinterpret_cast<malum::IORegistryEntry *>(&n->second);
}
malum::OSObject *kpi_IORegistryEntry_copyProperty(const void *self, const char *key) {
    const auto *n = static_cast<const Node *>(self);
    static Bytes number;
    ++g_held;
    if (n->numbers.count(key)) return reinterpret_cast<malum::OSObject *>(&number);
    const auto d = n->data.find(key);
    if (d != n->data.end()) return reinterpret_cast<malum::OSObject *>(const_cast<Bytes *>(&d->second));
    --g_held;
    return nullptr;
}
const void *kpi_OSData_getBytesNoCopy(const malum::OSObject *o) { return reinterpret_cast<const Bytes *>(o)->data(); }
unsigned int kpi_OSData_getLength(const malum::OSObject *o) {
    return static_cast<unsigned>(reinterpret_cast<const Bytes *>(o)->size());
}
malum::OSData *kpi_OSData_withBytes(const void *b, unsigned int n) {
    static Bytes made[4];
    static unsigned at = 0;
    Bytes &to = made[at++ % 4];
    to.assign(static_cast<const unsigned char *>(b), static_cast<const unsigned char *>(b) + n);
    ++g_held;
    return reinterpret_cast<malum::OSData *>(&to);
}
bool kpi_IORegistryEntry_setPropObj(void *self, const char *key, malum::OSObject *o) {
    static_cast<Node *>(self)->data[key] = *reinterpret_cast<Bytes *>(o);
    return true;
}
bool kpi_IORegistryEntry_setPropU64(void *self, const char *key, uint64_t v, unsigned int) {
    static_cast<Node *>(self)->numbers[key] = v;
    return true;
}
void kpi_OSObject_release(const malum::OSObject *) { --g_held; }
void malum_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}
}
int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char *what) {
        if (!ok) std::fprintf(stderr, "FAIL %s\n", what), ++failures;
    };
    /* step: 0x100 on the device, 1 in QEMU */
    const auto machine = [](unsigned cores, unsigned step, unsigned first = 0) {
        g_nodes.clear();
        g_nodes["/cpus"];
        for (unsigned i = 0; i < cores; ++i) {
            const unsigned reg = (first + i) * step;
            const auto *b = reinterpret_cast<const unsigned char *>(&reg);
            g_nodes["/cpus/cpu" + std::to_string(i)].data["reg"] = Bytes(b, b + 4);
        }
    };
    const auto types = [] {
        std::string s;
        for (unsigned i = 0; g_nodes.count("/cpus/cpu" + std::to_string(i)); ++i) {
            const auto &d = g_nodes["/cpus/cpu" + std::to_string(i)].data;
            const auto t = d.find("cluster-type");
            s += t == d.end() ? '-' : t->second.size() == 2 && t->second[1] == 0 ? static_cast<char>(t->second[0]) : '?';
        }
        return s;
    };
    const auto word = [](const char *node, const char *key) {
        unsigned v = ~0u;
        const auto &d = g_nodes[node].data;
        if (d.count(key) && d.at(key).size() == 4) std::memcpy(&v, d.at(key).data(), 4);
        return v;
    };
    using malum::mt6893_cpu_labels::publish;
    machine(8, 0x100);
    g_nodes["/cpus/cpu3"].numbers["logical-cpu-id"] = 77; /* the kernel's own stays */
    publish();
    check(types() == "EEEEPPPP", "device");
    check(word("/cpus", "e-core-count") == 4 && word("/cpus", "p-core-count") == 4, "counts");
    check(word("/cpus/cpu0", "l2-cache-size") == 131072 && word("/cpus/cpu4", "l2-cache-size") == 262144 &&
              word("/cpus/cpu7", "l2-cache-size") == 524288,
          "L2");
    check(g_nodes["/cpus/cpu3"].numbers["logical-cpu-id"] == 77 && g_nodes["/cpus/cpu5"].numbers["logical-cpu-id"] == 5, "numbers");
    machine(2, 0x100, 3); /* macos.cpus=18: one small and one big core */
    publish();
    check(types() == "EP", "some cores");
    machine(4, 1);
    publish();
    check(types() == "EEEE", "QEMU");
    g_args["malum_cpu_first_big"] = 2;
    publish();
    check(types() == "EEPP" && word("/cpus", "p-core-count") == 2, "QEMU with two kinds");
    machine(4, 1);
    g_args["malum_cpu_labels"] = 0;
    publish();
    check(types() == "----" && !g_nodes["/cpus"].data.count("e-core-count") && g_nodes["/cpus/cpu0"].numbers.empty(), "off");
    g_args.clear();
    g_nodes["/cpus/cpu1"].data["reg"].resize(2);
    publish();
    check(types() == "E-EE", "a node without reg");
    g_nodes.clear();
    publish();
    g_plane = false;
    publish();
    check(g_held == 0, "references");
    return failures != 0;
}
