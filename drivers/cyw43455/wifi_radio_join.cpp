/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include "wifi_radio.hpp"

#include "vma2_kpi.hpp"

namespace malum::wifi_native {
namespace {

struct Selection {
    ByteView ssid;
    const NetworkSearch &search;
    StationBss &selected;
    bool sae;
    bool open;
    uint32_t selected_rank = UINT32_MAX;
    bool found = false;
};

void select_bss(void *context, const ScanBss &bss) noexcept {
    auto &selection = *static_cast<Selection *>(context);
    const auto &search = selection.search;
    auto &selected = selection.selected;
    // Ported from Pectin (github.com/Cosmo/pectin, 7b9528af) by Cosmo; MIT license.
    // The rank accepts only access points that macOS chose for this network, so they need no name in the beacon.
    ScanBss named = bss;
    if (search.rank && hidden_ssid(bss.ssid)) named.ssid = selection.ssid;
    if (!matches_personal_network(named, selection.ssid, search.wanted_bssid)) return;
    const uint32_t rank = search.rank ? search.rank(search.rank_context, bss) : 0;
    if (rank == UINT32_MAX ||
        (selection.found &&
         (rank > selection.selected_rank || (rank == selection.selected_rank && bss.rssi <= selected.rssi))))
        return;
    const auto rsn = find_ie(bss.information_elements, 48);
    if (!selection.open && !rsn_personal(rsn, selection.sae)) return;
    copy_bss(bss, selection.open ? ByteView{} : rsn, selected);
    if (search.on_selected) search.on_selected(search.selected_context, named);
    selection.selected_rank = rank;
    selection.found = true;
}

} // namespace

void copy_bss(const ScanBss &bss, ByteView rsn, StationBss &selected) noexcept {
    mem_copy(selected.bssid, bss.bssid, 6);
    selected.chanspec = bss.chanspec;
    selected.rssi = bss.rssi;
    selected.channel = 0;
    selected.channel = bss.control_channel ? bss.control_channel
                                           : static_cast<uint8_t>(station_join_chanspec(selected) & 0xffu);
    const auto rsnxe = find_ie(bss.information_elements, 244);
    selected.rsnxe_bytes = rsnxe.count <= kRsnxeMax ? static_cast<uint8_t>(rsnxe.count) : 0;
    if (selected.rsnxe_bytes) mem_copy(selected.rsnxe, rsnxe.bytes, rsnxe.count);
    selected.sae_h2e = rsnxe.count >= 3 && (rsnxe.bytes[2] & (1u << 5));
    selected.rsn_bytes = static_cast<uint16_t>(rsn.count);
    if (rsn.count) mem_copy(selected.rsn, rsn.bytes, rsn.count);
}

bool join_network(RadioLink &radio, ByteView ssid, ByteView rsn, bool open, bool sae, const NetworkKey &key,
                  const NetworkSearch &search, StationBss &bss) noexcept {
    if (!ssid.count || ssid.count > 32 || !ssid.bytes) return false;
    constexpr uint8_t kDefaultWpa2Rsn[]{48,   20,   1, 0, 0x00, 0x0f, 0xac, 4,    1, 0, 0x00,
                                        0x0f, 0xac, 4, 1, 0,    0x00, 0x0f, 0xac, 2, 0, 0};
    // The same with SAE, and with management frame protection required.
    constexpr uint8_t kDefaultWpa3Rsn[]{48,   20,   1, 0, 0x00, 0x0f, 0xac, 4,    1, 0,    0x00,
                                        0x0f, 0xac, 4, 1, 0,    0x00, 0x0f, 0xac, 8, 0xc0, 0};
    sae = sae && !open;
    if (!open && !rsn.count) rsn = {sae ? kDefaultWpa3Rsn : kDefaultWpa2Rsn, sizeof(kDefaultWpa2Rsn)};
    if (!open && (!rsn_personal(rsn, sae) || rsn.count > kRsnIeMax)) return false;
    if (radio.station() != RadioLink::Station::Idle) (void)radio.disconnect();
    const bool have_key = key.bytes && key.count;
    if (!open && !sae && have_key && (key.passphrase || key.count != 32)) {
        klog("[MALUM-WIFI-NATIVE] WPA2 join without a usable key (len=%u pass=%u)\n",
             key.passphrase ? 0 : key.count, key.passphrase);
        return false;
    }

    Selection selection{ssid, search, bss, sae, open};
    constexpr JoinScan everywhere{nullptr, 0, false};
    const auto *scans = search.scan_count ? search.scans : &everywhere;
    const unsigned scan_count = search.scan_count ? search.scan_count : 1;
    // A step that fails is not the end: the network may still be found by the next one.
    bool stopped = false;
    for (unsigned step = 0; step < scan_count && !selection.found && !stopped; ++step) {
        const ScanTarget target{scans[step].active, scans[step].channels, scans[step].count, &ssid,
                                scans[step].active ? 1u : 0u};
        ScanCompletion completion{};
        (void)radio.scan(select_bss, &selection, &completion, &target);
        stopped = completion.stopped;
    }
    if (stopped || !selection.found || !station_join_chanspec(bss) || (sae && !bss.channel)) {
        klog("[MALUM-WIFI-NATIVE] no matching BSS for %s (requested=%04x)\n",
             open ? "Open" : (sae ? "WPA3-SAE" : "WPA2-PSK"), mac_tag(search.wanted_bssid));
        return false;
    }
    return radio.join({ssid, open ? ByteView{} : rsn, bss, open, sae, !open && have_key});
}

} // namespace malum::wifi_native
