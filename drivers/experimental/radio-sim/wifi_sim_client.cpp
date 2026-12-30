// SPDX-License-Identifier: MIT
/* A client for the Wi-Fi interface inside the kernel, for systems without airportd. Its requests take airportd's way from
 * the point where Apple's user client has checked the entitlement: apple80211RouteExternal() under the command gate.
 * From there on it is all Apple's code: request handlers, scan and join managers, and our interface below. Pings go
 * through an ordinary socket. */
#include "wifi_sim.hpp"

#include "vma2_kpi.hpp"
#include "wifi_native_registry.hpp"
#include "wifi_sim_radio.hpp"

// Only this file uses these. build_mt6893_kext.py resolves them.
extern "C" {
int kpi_apple80211RouteExternal(void *interface, void *client, uint64_t command, void *request,
                                bool from_client, bool reserved);
void kpi_IONetworkStack_registerAllNetworkInterfaces(void *stack);
int kpi_sock_socket(int domain, int type, int protocol, void *upcall, void *cookie, void **socket);
int kpi_sock_ioctl(void *socket, unsigned long request, void *argument);
int kpi_sock_connect(void *socket, const void *address, int flags);
int kpi_sock_send(void *socket, const void *message, int flags, size_t *sent);
int kpi_sock_receive(void *socket, void *message, int flags, size_t *received);
void kpi_sock_close(void *socket);
}

namespace malum::wifi_native::sim {
namespace {

using native::WclKernelTarget;

constexpr uint64_t kSet = 0x802869c8, kGet = 0xc02869c9; // SIOCSA80211, SIOCGA80211
constexpr uint32_t kScanRequest = 10, kScanResult = 11, kState = 13, kPower = 19, kAssociate = 20,
                   kDisassociate = 22;
constexpr uint32_t kRunning = 4; // APPLE80211_S_RUN
constexpr unsigned kScanBytes = 5528, kScanResultBytes = 2280, kAssociateBytes = 656;

struct Request { // apple80211req
    char interface[16];
    uint32_t type;
    int32_t value;
    uint32_t bytes;
    uint32_t reserved;
    void *data;
};
static_assert(sizeof(Request) == 40);

struct Client {
    WclKernelTarget target{};
    unsigned passed = 0, failed = 0;
    bool silent = false;
    alignas(8) uint8_t data[kScanBytes]{};
};

IOReturn route(OSObject *, void *station, void *command, void *request, void *) noexcept {
    return kpi_apple80211RouteExternal(station, nullptr, *static_cast<const uint64_t *>(command), request,
                                       true, false);
}

int ask(Client &client, uint64_t command, uint32_t type, unsigned bytes) noexcept {
    Request request{"en0", type, 0, bytes, 0, client.data};
    return kpi_IO80211CommandGate_runAction(reinterpret_cast<malum::IO80211CommandGate *>(client.target.gate),
                                            route, client.target.station, &command, &request, nullptr);
}

void result(Client &client, const char *what, bool ok) noexcept {
    klog("[MALUM-WIFI-TEST] %s: %s\n", ok ? "PASS" : "FAIL", what);
    ++(ok ? client.passed : client.failed);
}

uint32_t state(Client &client) noexcept {
    mem_zero(client.data, 8);
    const int rc = ask(client, kGet, kState, 8);
    return rc ? UINT32_MAX : load_le32(client.data + 4);
}

// Waits until the state is, or no longer is, "running". Returns the milliseconds, or 0 when the time was up.
unsigned wait_running(Client &client, bool running, unsigned limit_ms) noexcept {
    for (unsigned waited = 1; waited <= limit_ms; waited += 100) {
        if ((state(client) == kRunning) == running) return waited;
        kpi_IOSleep(100);
    }
    return 0;
}

bool power_on(Client &client) noexcept {
    mem_zero(client.data, 24);
    store_le32(client.data, 1);
    store_le32(client.data + 4, 1);
    store_le32(client.data + 8, 1);
    const int rc = ask(client, kSet, kPower, 24);
    klog("[MALUM-WIFI-TEST] power on rc=0x%x\n", rc);
    return !rc;
}

// 1: on, 0: off, -1: no answer.
int power(Client &client) noexcept {
    mem_zero(client.data, 24);
    return ask(client, kGet, kPower, 24) ? -1 : static_cast<int>(load_le32(client.data + 8));
}

// Prints what macOS's scan cache holds and returns how many of our networks are in it.
unsigned scan(Client &client) noexcept {
    mem_zero(client.data, sizeof(client.data));
    store_le32(client.data, 1);
    store_le32(client.data + 4, 3);  // Any kind of network.
    store_le32(client.data + 52, 1); // Active.
    store_le16(client.data + 60, 110);
    const int rc = ask(client, kSet, kScanRequest, kScanBytes);
    klog("[MALUM-WIFI-TEST] scan request rc=0x%x\n", rc);
    if (rc) return 0;
    unsigned found = 0;
    int last = 0;
    for (unsigned waited = 0; waited < 20000; waited += 250) {
        mem_zero(client.data, kScanResultBytes);
        last = ask(client, kGet, kScanResult, kScanResultBytes);
        if (!last) {
            char name[33]{};
            const unsigned length = client.data[96];
            if (length <= 32) mem_copy(name, client.data + 97, length);
            klog("[MALUM-WIFI-TEST]   \"%s\" %04x channel %u\n", name, mac_tag(client.data + 28),
                 load_le32(client.data + 8));
            for (unsigned i = 0; i < kNetworkCount; ++i)
                found += same_bytes(client.data + 28, kNetworks[i].bssid, 6);
            waited = 0;
            if (found > 64) break; // Never ends.
            continue;
        }
        if (found) break;
        kpi_IOSleep(250);
    }
    klog("[MALUM-WIFI-TEST] scan found=%u last rc=0x%x\n", found, last);
    return found;
}

int associate(Client &client, const char *name, const char *password) noexcept {
    const auto *network = find_network(text(name));
    if (!network) return -1;
    auto *data = client.data;
    mem_zero(data, kAssociateBytes);
    const auto ssid = text(name), rsn = rsn_element(network->security), secret = text(password);
    store_le32(data, 1);
    store_le16(data + 4, 2); // Infrastructure.
    store_le32(data + 8, 1); // Open System authentication; SAE is in the upper type.
    store_le32(data + 12, network->security == Security::Open   ? 0
                          : network->security == Security::Wpa2 ? 8
                                                                : 0x1000);
    store_le32(data + 16, static_cast<uint32_t>(ssid.count));
    mem_copy(data + 20, ssid.bytes, ssid.count);
    auto *key = data + 60;
    store_le32(key, 1);
    if (network->security != Security::Open) { // As airportd does it, for WPA2 too: the password.
        store_le32(key + 4, static_cast<uint32_t>(secret.count));
        store_le32(key + 8, native::kCipherSaePassword);
        mem_copy(key + 16, secret.bytes, secret.count);
    }
    store_le16(data + 208, static_cast<uint16_t>(rsn.count));
    mem_copy(data + 210, rsn.bytes, rsn.count);
    data[468] = 8; // The address to use on this network follows.
    mem_copy(data + 508, kOwnAddress, sizeof(kOwnAddress));
    const int rc = ask(client, kSet, kAssociate, kAssociateBytes);
    klog("[MALUM-WIFI-TEST] join \"%s\" rc=0x%x\n", name, rc);
    return rc;
}

void disassociate(Client &client) noexcept {
    mem_zero(client.data, 32);
    store_le32(client.data, 1);
    const int rc = ask(client, kSet, kDisassociate, 8);
    klog("[MALUM-WIFI-TEST] leave rc=0x%x idle after %u ms\n", rc, wait_running(client, false, 5000));
}

struct Address { // sockaddr_in
    uint8_t length, family, port[2], ip[4], zero[8];
};
constexpr Address address(const uint8_t (&ip)[4]) noexcept {
    return {16, 2, {}, {ip[0], ip[1], ip[2], ip[3]}, {}};
}

// configd names new interfaces. Where it does not run, as in the restore environment, nothing appears without this.
void name_interfaces() noexcept {
    auto *stack = kpi_IOService_copyMatchingService(kpi_IOService_serviceMatching("IONetworkStack", nullptr));
    if (stack) kpi_IONetworkStack_registerAllNetworkInterfaces(stack);
    klog("[MALUM-WIFI-TEST] IONetworkStack found=%u\n", stack != nullptr);
    kpi_IOSleep(1000);
}

// ifconfig en0 10.77.0.2/24 up
bool configure() noexcept {
    void *socket = nullptr;
    if (kpi_sock_socket(2, 2, 0, nullptr, nullptr, &socket)) return false;
    struct {
        char name[16];
        uint16_t flags;
        uint8_t rest[14];
    } flags{"en0", 0x0001 | 0x8000 | 0x2 | 0x800, {}}; // Up, multicast, broadcast, simplex.
    static_assert(sizeof(flags) == 32);
    int up = kpi_sock_ioctl(socket, 0x80206910, &flags);
    if (up == 6) { // ENXIO: there is no en0 yet.
        name_interfaces();
        up = kpi_sock_ioctl(socket, 0x80206910, &flags);
    }
    struct {
        char name[16];
        Address own, broadcast, mask;
    } alias{"en0", address(kSimStationIp), address({10, 77, 0, 255}), address({255, 255, 255, 0})};
    static_assert(sizeof(alias) == 64);
    const int set = kpi_sock_ioctl(socket, 0x8040691a, &alias);
    kpi_sock_close(socket);
    klog("[MALUM-WIFI-TEST] en0 up rc=%d, address rc=%d\n", up, set);
    return !up && (!set || set == 17); // EEXIST: from an earlier network.
}

unsigned ping(unsigned count) noexcept {
    struct Vector {
        void *data;
        size_t bytes;
    };
    struct Message {
        void *name;
        uint32_t name_bytes, pad;
        Vector *vectors;
        int32_t vector_count, pad2;
        void *control;
        uint32_t control_bytes;
        int32_t flags;
    };
    static_assert(sizeof(Message) == 48);
    void *socket = nullptr;
    const auto host = address(kSimHostIp);
    int rc = kpi_sock_socket(2, 2, 1, nullptr, nullptr, &socket); // ICMP datagrams
    if (!rc) rc = kpi_sock_connect(socket, &host, 0);
    unsigned answered = 0;
    uint64_t longest = 0;
    for (unsigned number = 1; !rc && number <= count; ++number) {
        uint8_t packet[64]{8, 0, 0, 0, 0x4d, 0x57, 0, static_cast<uint8_t>(number)};
        uint32_t sum = 0;
        for (unsigned i = 0; i < sizeof(packet); i += 2)
            sum += net_u16(packet + i);
        sum = (sum & 0xffff) + (sum >> 16);
        packet[2] = static_cast<uint8_t>(~sum >> 8);
        packet[3] = static_cast<uint8_t>(~sum);
        Vector out{packet, sizeof(packet)};
        Message message{nullptr, 0, 0, &out, 1, 0, nullptr, 0, 0};
        size_t bytes = 0;
        const uint64_t began = now_usec();
        rc = kpi_sock_send(socket, &message, 0, &bytes);
        for (unsigned waited = 0; !rc && waited < 1000; waited += 2) {
            uint8_t reply[128]{};
            Vector in{reply, sizeof(reply)};
            Message received{nullptr, 0, 0, &in, 1, 0, nullptr, 0, 0};
            bytes = 0;
            if (kpi_sock_receive(socket, &received, 0x80, &bytes)) { // Do not wait.
                kpi_IOSleep(2);
                continue;
            }
            const unsigned header = (reply[0] & 15u) * 4;
            if (bytes != header + sizeof(packet) || reply[header] || reply[header + 7] != number) continue;
            const uint64_t took = now_usec() - began;
            if (took > longest) longest = took;
            ++answered;
            break;
        }
    }
    if (socket) kpi_sock_close(socket);
    klog("[MALUM-WIFI-TEST] ping 10.77.0.1: %u of %u answered, longest %llu us, rc=%d\n", answered, count,
         longest, rc);
    return answered;
}

enum class Join : uint8_t { Refused, TimedOut, Running }; // Refused: macOS did not even try.

Join join(Client &client, const char *name, const char *password, unsigned limit_ms) noexcept {
    if (associate(client, name, password)) return Join::Refused;
    const unsigned took = wait_running(client, true, limit_ms);
    klog("[MALUM-WIFI-TEST] state=%u after %u ms\n", state(client), took ? took : limit_ms);
    return took ? Join::Running : Join::TimedOut;
}

void run(void *context) noexcept {
    auto &client = *static_cast<Client *>(context);
    for (unsigned waited = 0; waited < 60 && !native::station_target(client.target); ++waited)
        kpi_IOSleep(500);
    result(client, "interface registered", client.target.gate != nullptr);
    if (client.target.gate) {
        kpi_IOSleep(1000);
        if (client.silent) { // Seven starts fail: three before this, three now, and one of the next three.
            result(client, "the interface is there, switched off", power(client) == 0);
            (void)power_on(client);
            kpi_IOSleep(2000);
            result(client, "still off after three more failures", power(client) == 0);
            (void)power_on(client);
            kpi_IOSleep(2000);
            result(client, "switching it on again starts the radio", power(client) == 1);
        } else {
            (void)power_on(client);
        }
        result(client, "scan finds the networks", scan(client) >= kNetworkCount - 1);
        constexpr const char *kWorking[]{"Malum Open", "Malum WPA2", "Malum WPA3"};
        for (const char *name : kWorking) {
            klog("[MALUM-WIFI-TEST] --- %s\n", name);
            result(client, "join", join(client, name, kPassword, 15000) == Join::Running);
            result(client, "ping", configure() && ping(10) == 10);
            disassociate(client);
        }
        klog("[MALUM-WIFI-TEST] --- failures\n");
        result(client, "wrong WPA2 password is refused",
               join(client, "Malum WPA2", "not the password", 12000) == Join::TimedOut);
        disassociate(client);
        result(client, "silent access point times out",
               join(client, "Malum Silent", kPassword, 12000) == Join::TimedOut);
        disassociate(client);
        bool up = join(client, "Malum Vanishing", kPassword, 15000) == Join::Running;
        result(client, "link ends when the network vanishes", up && wait_running(client, false, 20000));
        disassociate(client);
        up = join(client, "Malum Breaking", nullptr, 15000) == Join::Running;
        result(client, "link ends when the radio breaks", up && wait_running(client, false, 20000));
        kpi_IOSleep(3000);
        up = scan(client) && join(client, "Malum Open", nullptr, 15000) == Join::Running;
        result(client, "join again after the restart", up);
        result(client, "ping again", ping(10) == 10);
    }
    klog("[MALUM-WIFI-TEST] done: %u passed, %u failed\n", client.passed, client.failed);
    kpi_IOFreeData(&client, sizeof(client));
    kpi_IOExitThread();
}

} // namespace

bool start_test_client(bool silent) noexcept {
    void *memory = kpi_IOMallocData(sizeof(Client));
    if (!memory) return false;
    mem_zero(memory, sizeof(Client));
    static_cast<Client *>(memory)->silent = silent;
    if (kpi_IOCreateThread(run, memory)) return true;
    kpi_IOFreeData(memory, sizeof(Client));
    return false;
}

} // namespace malum::wifi_native::sim
