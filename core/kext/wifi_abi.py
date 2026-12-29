# SPDX-License-Identifier: MIT
"""What the Wi-Fi code assumes about Apple's IO80211, WCL, Skywalk and CoreCapture code, checked against the kernelcache.

gen_vma2_kpi.py calls this in every build that has a kernelcache, so a kernel that differs stops the build:

- the virtual functions we replace or call are found by name (WIFI_SLOTS), and every pure virtual one has to be ours;
- class sizes, and the sizes of the messages and requests, are read out of Apple's code;
- fields inside the structures cannot be read out. The functions that write or read them are compared with the ones that
  were examined for this kernel (AUDITED), by a hash of their code without addresses.

After a new kernel: compare each function that is reported with the old kernel's (line numbers of log messages change every
time), correct the C++ side where needed, then update AUDITED with the output of
python3 drivers/cyw43455/wifi_abi.py KERNELCACHE
"""
from __future__ import annotations

import hashlib
import struct
import sys
from bisect import bisect_right
from pathlib import Path

VIRT_BASE = 0xFFFFFE0007004000
Symbols = dict[str, int]

# constant, class whose vtable names the function, part of the function's name, slot in 26C91
INFRA, CORE = "28AppleBCMWLANSkywalkInterface", "16AppleBCMWLANCore"
WIFI_SLOTS: tuple[tuple[str, str, str, int], ...] = (
    ("kSlotWifiStaEnable", INFRA, "6enableEj", 272),
    ("kSlotWifiStaDisable", INFRA, "7disableEj", 273),
    ("kSlotWifiStaSetLinkLayerAddress", INFRA, "19setLinkLayerAddressEP10ether_addr", 346),
    ("kSlotWifiStaGetPowersave", INFRA, "12getPOWERSAVEE", 485),
    ("kSlotWifiStaTxPower", INFRA, "10getTXPOWERE", 486),
    ("kSlotWifiStaGuardInterval", INFRA, "17getGUARD_INTERVALE", 491),
    ("kSlotWifiStaMcs", INFRA, "6getMCSE", 492),
    ("kSlotWifiStaVhtMcs", INFRA, "10getMCS_VHTE", 495),
    ("kSlotWifiStaStreams", INFRA, "6getNSSE", 523),
    ("kSlotWifiStaExtendedBssInfo", INFRA, "24getWCL_EXTENDED_BSS_INFOE", 546),
    ("kSlotWifiStaSetPowersave", INFRA, "12setPOWERSAVEE", 568),
    ("kSlotWifiStaOffloadArp", INFRA, "14setOFFLOAD_ARPE", 578),
    ("kSlotWifiStaPmMode", INFRA, "10setPM_MODEE", 605),
    ("kSlotWifiStaRealTimeMode", INFRA, "21setWCL_REAL_TIME_MODEE", 616),
    ("kSlotWifiStaArpMode", INFRA, "15setWCL_ARP_MODEE", 617),
    ("kSlotWifiStaQosParams", INFRA, "17setWCL_QOS_PARAMSE", 622),
    ("kSlotWifiStaIpv4Params", INFRA, "14setIPV4_PARAMSE", 644),
    ("kSlotWifiStaFastLane", INFRA, "23setWCL_UPDATE_FAST_LANEE", 652),
    ("kSlotWorkLoopAddSource", "16IO80211WorkQueue", "14addEventSourceEP13IOEventSource", 44),
    ("kSlotWorkLoopRemoveSource", "16IO80211WorkQueue", "17removeEventSourceEP13IOEventSource", 45),
    ("kSlotEventSourceEnable", "26IOSkywalkTxSubmissionQueue", "6enableEv", 46),
    ("kSlotEventSourceDisable", "26IOSkywalkTxSubmissionQueue", "7disableEv", 47),
)
# The same slot has to hold the same function in these classes too.
SAME_SLOTS = (
    ("26IOSkywalkRxCompletionQueue", "6enableEv", "kSlotEventSourceEnable"),
    ("26IOSkywalkRxCompletionQueue", "7disableEv", "kSlotEventSourceDisable"),
    ("26IOSkywalkTxCompletionQueue", "6enableEv", "kSlotEventSourceEnable"),
    ("26IOSkywalkTxCompletionQueue", "7disableEv", "kSlotEventSourceDisable"),
    ("11CCLogStream", "5startEP9IOService", "kSlotStart"),
    ("11CCLogStream", "4stopEP9IOService", "kSlotStop"),
    ("12CCDataStream", "5startEP9IOService", "kSlotStart"),
    ("12CCDataStream", "4stopEP9IOService", "kSlotStop"),
    ("9CCLogPipe", "4stopEP9IOService", "kSlotStop"),
    ("10CCDataPipe", "4stopEP9IOService", "kSlotStop"),
)
# The first of the requests that IO80211InfraProtocol leaves to the driver. All from here on are pure virtual.
FIRST_REQUEST = ("kSlotWifiStaFirstRequest", 483)

CLASS_SIZES = (  # constant, class, size
    ("kWifiControllerBytes", "17IO80211Controller", 0x128),
    ("kWifiStationBytes", "20IO80211InfraProtocol", 0x130),
)
MESSAGE_SIZES = (  # constant, message number, bytes: from the calls of postMessage() in Apple's Broadcom driver
    ("kWifiDriverAvailableBytes", 0x37, 0xF8),
    ("kWifiLinkQualityBytes", 0x27, 592),
    ("kWifiDeauthBytes", 0xCB, 20),
    ("kWifiAssocBytes", 0xD3, 28),
    ("kWifiSetSsidBytes", 0xD4, 20),
    ("kWifiConnectBytes", 0xD5, 164),
    ("kWifiLinkStatusBytes", 0xD8, 16),
    ("kWifiScanDoneBytes", 0xED, 4),
)
IOCTL = "P17IO80211ControllerP23IO80211SkywalkInterfaceP20IO80211APIUserClientP13apple80211req"
REQUEST_SIZES = (  # constant, function that handles the structure and holds its size, bytes
    ("kWifiScanRequestBytes", "__ZN14WCLScanManager11sendRequestEP14WCLScanRequest", 0x1550),
    ("kWifiAssociateBytes", "__ZN14WCLJoinManager27handleSendCandidateToDriverEPv", 0x6FC),
    ("kWifiSupportedChannelBytes", f"__ZL21getSUPPORTED_CHANNELS{IOCTL}", 0x12D8),
    ("kWifiRssiBytes", f"__ZL7getRSSI{IOCTL}", 52),
    ("kWifiCapabilityBytes", f"__ZL20getCARD_CAPABILITIES{IOCTL}", 0x1C),
    ("kWifiCipherKeyBytes", f"__ZL13setCIPHER_KEY{IOCTL}", 148),
    ("kWifiRateBytes", f"__ZL7getRATE{IOCTL}", 24),
    ("kWifiRegistrationBytes", "__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm", 0x130),
)

# Functions whose structures we fill in or read, and IO80211Controller's life cycle, as examined in 26C91.
# The last seven are for wifi_sim_client.cpp.
AUDITED: dict[str, str] = {
    "__ZN16AppleBCMWLANCore10getCHANNELEP23apple80211_channel_data": "228dc16631fc2bed",
    "__ZN16AppleBCMWLANCore12getPOWERSAVEEP25apple80211_powersave_data": "f09f07ba065132d6",
    "__ZN16AppleBCMWLANCore10getTXPOWEREP23apple80211_txpower_data": "cb03e1ce7eb73277",
    "__ZN16AppleBCMWLANCore7getRATEEP20apple80211_rate_data": "8cbbfe6a81cbbd1b",
    "__ZN16AppleBCMWLANCore10getOP_MODEEP22apple80211_opmode_data": "633202615d3a7aaf",
    "__ZN16AppleBCMWLANCore7getRSSIEP20apple80211_rssi_data": "ed1553407f4c4a81",
    "__ZN16AppleBCMWLANCore21getSUPPORTED_CHANNELSEP27apple80211_sup_channel_data": "5fd98ffec1ac4df4",
    "__ZN16AppleBCMWLANCore17getGUARD_INTERVALEP30apple80211_guard_interval_data": "e37cb2d4f65628c3",
    "__ZN16AppleBCMWLANCore6getMCSEP19apple80211_mcs_data": "b94d54517c3966e2",
    "__ZN16AppleBCMWLANCore10getMCS_VHTEP23apple80211_mcs_vht_data": "f256752d3499f593",
    "__ZN16AppleBCMWLANCore6getNSSEP19apple80211_nss_data": "cffd304b27096a62",
    "__ZN16AppleBCMWLANCore10getHW_ADDREP25apple80211_hw_mac_address": "fdc94b926685531b",
    "__ZN16AppleBCMWLANCore15getWCL_BSS_INFOEP21apple80211_beacon_msg": "5e667521c25dae3b",
    "__ZN16AppleBCMWLANCore23getWCL_TRAFFIC_COUNTERSEP31apple80211_wcl_traffic_counters": "7f55d61dd1cc6c37",
    "__ZN16AppleBCMWLANCore24getWCL_EXTENDED_BSS_INFOEP28apple80211_extended_bss_info": "7817de3ab8457295",
    "__ZN16AppleBCMWLANCore13setCIPHER_KEYEP14apple80211_key": "93885017d1ecf4c4",
    "__ZN16AppleBCMWLANCore20setWCL_LEAVE_NETWORKEP24apple80211_leave_network": "dc290772cb383c3f",
    "__ZN16AppleBCMWLANCore17setWCL_SCAN_ABORTEPv": "cd8cb3aabcc55dcd",
    "__ZN16AppleBCMWLANCore17setWCL_JOIN_ABORTEP25apple80211_wcl_abort_join": "84eae00cddf1f4ca",
    "__ZN16AppleBCMWLANCore15setWCL_SCAN_REQEP21apple80211ScanRequest": "e235a0733c2f9120",
    "__ZN16AppleBCMWLANCore16setWCL_ASSOCIATEEP25apple80211AssocCandidates": "86ca626f5719a26e",
    "__ZN16AppleBCMWLANCore17getDRIVER_VERSIONEP23IO80211SkywalkInterfaceP23apple80211_version_data": "168547fc06d04548",
    "__ZN16AppleBCMWLANCore19getHARDWARE_VERSIONEP23IO80211SkywalkInterfaceP23apple80211_version_data": "9a73b6a4adf36336",
    "__ZN16AppleBCMWLANCore20getCARD_CAPABILITIESEP23IO80211SkywalkInterfaceP26apple80211_capability_data": "2f95737f4a093bbe",
    "__ZN16AppleBCMWLANCore8getPOWEREP23IO80211SkywalkInterfaceP21apple80211_power_data": "b04dceb3067ee824",
    "__ZN16AppleBCMWLANCore8setPOWEREP23IO80211SkywalkInterfaceP21apple80211_power_data": "ef74a128c14bcd91",
    "__ZN16AppleBCMWLANCore15getCOUNTRY_CODEEP23IO80211SkywalkInterfaceP28apple80211_country_code_data": "033dba2e88377171",
    "__ZN16AppleBCMWLANCore15setCOUNTRY_CODEEP23IO80211SkywalkInterfaceP28apple80211_country_code_data": "e4d1cb4ac771ec1e",
    "__ZN28AppleBCMWLANSkywalkInterface13setMacAddressER12mloAddrArray": "1d8eb6c6191b0def",
    "__ZN23AppleBCMWLANJoinAdapter10handleAuthEP14wl_event_msg_t": "80e7b004b2867297",
    "__ZN23AppleBCMWLANJoinAdapter11handleAssocEP14wl_event_msg_t": "a1049c8f10947b04",
    "__ZN23AppleBCMWLANJoinAdapter13handleSetSSIDEP14wl_event_msg_t": "12e60a6a871045f5",
    "__ZN23AppleBCMWLANJoinAdapter19sendConnectCompleteEv": "153943877b029cac",
    "__ZN22AppleBCMWLANNetAdapter10handleLinkEP14wl_event_msg_t": "6788524340c5e74c",
    "__ZN15AppleBCMWLANLQM9updateLQMEP25apple80211_lqm_event_datab": "51a5631c02d3a959",
    "__ZN16AppleBCMWLANCore23sendDeauthDissasocEventEP14wl_event_msg_t": "86cc5bd9517fafab",
    "__ZN16AppleBCMWLANCore7powerOnEv": "ba6b55c14b3a7b0d",
    "__ZN14WCLScanManager11sendRequestEP14WCLScanRequest": "733feb22ffbafd9f",
    "__ZN14WCLScanManager20scanDoneEventHandlerER20bulletinBoardMessage": "79408b9712760930",
    "__ZN14WCLJoinManager27handleSendCandidateToDriverEPv": "21b5914dbc7fc302",
    "__ZN14WCLJoinManager29authAssocCompleteEventHandlerER20bulletinBoardMessage": "c3186fde2f485787",
    "__ZN14WCLJoinManager27connectCompleteEventHandlerER20bulletinBoardMessage": "a230d2d0c11b495f",
    "__ZN13WCLNetManager13linkStatusIndER20bulletinBoardMessage": "39a9bce60e20b4aa",
    "__ZN17WCLDeauthDisassoc20handleDeauthDisassocEP43apple80211_message_deauth_dissasoc_received": "dd44466e3434e91a",
    "__ZN17WCLMngFrameRouter22scanResultEventHandlerER20bulletinBoardMessage": "7430e5918275734b",
    "__ZN21WCLSystemStateManager27driverAvailableEventHandlerER20bulletinBoardMessage": "4f5215693b35edba",
    "__ZN17WCLDeauthDisassoc12handleDeauthEP43apple80211_message_deauth_dissasoc_received": "131c7f3a6789bbb0",
    "__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm": "393afaf90d9dd7f6",
    "__ZN26IOSkywalkEthernetInterface20copyRegistrationInfoEPKNS_16RegistrationInfoE": "970fa13eccbeed2b",
    "__ZN21IO80211InfraInterface30registerInfraEthernetInterfaceEPN26IOSkywalkEthernetInterface16RegistrationInfoEPP20IOSkywalkPacketQueuejP25IOSkywalkPacketBufferPoolS7_": "90dbb785bbdd7431",
    "__ZN25IOSkywalkNetworkInterface24registerNetworkInterfaceEPKNS_16RegistrationInfoEPP20IOSkywalkPacketQueuejP25IOSkywalkPacketBufferPoolS7_j": "60e3b8bfde0c0a55",
    "__ZN25IOSkywalkPacketBufferPool12initWithNameEPKcP8OSObjectjPKNS_11PoolOptionsE": "92206b18e4d1cd99",
    "__ZN6CCPipe21withOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions": "e523b41832874b19",
    "__ZN9CCLogPipe25initWithOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions": "b70ce1ef9ce13cd5",
    "__ZN10CCDataPipe25initWithOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions": "08fe2dd933488091",
    "__ZN6CCPipe25initWithOwnerNameCapacityEP9IOServicePKcS3_PK13CCPipeOptions": "50e6dfc375778b5d",
    "__ZN8CCStream19initWithPipeAndNameEP6CCPipePKcPK15CCStreamOptions": "02304c27822284f1",
    "__ZN11CCLogStream19initWithPipeAndNameEP6CCPipePKcPK15CCStreamOptions": "4b0135008ee4b93e",
    "__ZN12CCDataStream19initWithPipeAndNameEP6CCPipePKcPK15CCStreamOptions": "9527e1c370620aaf",
    "__ZN17IO80211Controller4initEP12OSDictionary": "cd795664421b3950",
    "__ZN17IO80211Controller5startEP9IOService": "0d0797001b963984",
    "__ZN17IO80211Controller4stopEP9IOService": "bd793d84a04b310f",
    "__ZN17IO80211Controller15attachInterfaceEP8OSObjectP9IOService": "b2bddb61bb981bdb",
    "__ZN21IO80211InfraInterface4initEv": "7e6326d90c48908c",
    "__ZN21IO80211InfraInterface5startEP9IOService": "045884176c6de466",
    "__ZN14WCLJoinRequest43checkValidationForApple80211AssociationDataEP21apple80211_assoc_data": "8a89a094714b13f2",
    "__ZN14WCLJoinRequest31checkValidationForApple80211KeyEP14apple80211_key": "0caa511c09a4d6bd",
    "__ZN14WCLJoinManager17handleJoinRequestEPv": "3f115c8bb594bbff",
    "__ZN20IO80211ScanSanitizer16validateScanDataEP20apple80211_scan_data": "cdd744393e9583f7",
    "__ZNK16IO80211BSSBeacon12toScanResultER22apple80211_scan_result": "5f81ecb289b09108",
    "__Z23apple80211RouteExternalP23IO80211SkywalkInterfaceP20IO80211APIUserClientmP13apple80211reqbb": "280aab6d3b2fbb47",
    "__ZN14IONetworkStack28registerAllNetworkInterfacesEv": "8594b5b878297414",
}


class Kernel:
    def __init__(self, raw: bytes, symbols: Symbols):
        self.raw, self.symbols = raw, symbols
        self.starts = sorted(set(symbols.values()))
        self.code_va, size = self._executable()
        self.code = struct.unpack_from(f"<{size // 4}I", raw, self.code_va - VIRT_BASE)

    def _executable(self) -> tuple[int, int]:
        pos = 32
        for _ in range(struct.unpack_from("<I", self.raw, 16)[0]):
            cmd, size = struct.unpack_from("<II", self.raw, pos)
            if cmd == 0x19 and self.raw[pos + 8:pos + 24].rstrip(b"\0") == b"__TEXT_EXEC":
                return struct.unpack_from("<QQ", self.raw, pos + 24)
            pos += size
        raise RuntimeError("the kernelcache has no __TEXT_EXEC segment")

    def body(self, name: str) -> tuple[int, ...]:
        """The function's instructions, up to the next symbol."""
        if name not in self.symbols:
            raise RuntimeError(f"Wi-Fi ABI: {name} is not in this kernel")
        start = (self.symbols[name] - self.code_va) // 4
        end = (self.starts[bisect_right(self.starts, self.symbols[name])] - self.code_va) // 4
        if not 0 <= start < end <= len(self.code):
            raise RuntimeError(f"Wi-Fi ABI: {name} is not a function")
        return self.code[start:end]


def move_immediate(insn: int) -> tuple[int, int] | None:
    """(register, value) of a MOVZ."""
    if insn & 0x7F800000 != 0x52800000:
        return None
    return insn & 31, (insn >> 5 & 0xFFFF) << 16 * (insn >> 21 & 3)


def branch_target(index: int, insn: int) -> int:
    delta = insn & 0x3FFFFFF
    return index + delta - ((delta >> 25) << 26)


def without_pointer_authentication(insn: int) -> int:
    """The same instruction as in a kernel whose pointer authentication build_vm_images.py has taken out."""
    if insn & 0xFFFF0000 == 0xDAC10000 and insn >> 10 & 0x3F < 0x12 or insn & 0xFFFFFC1F in (0xD503201F, 0xD503241F) \
            and insn >> 5 & 0x7F in (*range(8, 16), *range(24, 32), 7):
        return 0xD503201F  # PAC*, AUT*, XPAC*
    if insn & 0xFEFFF800 == 0xD61F0800 or insn & 0xFEFFF800 == 0xD63F0800:
        return insn & 0xFEFFF3E0  # BRA*, BLRA*
    return 0xD65F03C0 if insn & 0xFFFFFBFF == 0xD65F0BFF else insn  # RETA*


def fingerprint(body: tuple[int, ...]) -> str:
    """Hash of a function without what depends only on where things lie: call targets and page offsets of globals."""
    out, pages = [], set()
    for i, insn in enumerate(map(without_pointer_authentication, body)):
        rd, rn = insn & 31, insn >> 5 & 31
        load_store = insn & 0x3B000000 == 0x39000000  # unsigned immediate
        if insn & 0x9F000000 == 0x90000000:  # ADRP
            pages.add(rd)
            insn &= 0x9F00001F
        elif insn & 0x7C000000 == 0x14000000:  # B, BL
            call = insn >> 31
            if call or not 0 <= branch_target(i, insn) < len(body):
                insn &= 0xFC000000
            if call:
                pages -= set(range(18))
        elif rn in pages and (load_store or insn & 0x7F800000 == 0x11000000):
            insn &= 0xFFC003FF
            if rd == rn or load_store and insn & 0x400000:
                pages.discard(rd)
        elif not (load_store and not insn & 0x400000):
            pages.discard(rd)
        out.append(insn)
    return hashlib.sha256(struct.pack(f"<{len(out)}I", *out)).hexdigest()[:16]


def class_size(kernel: Kernel, name: str) -> int:
    """The size that the class passes to OSMetaClass::OSMetaClass(name, superclass, size)."""
    found = [m[1] for m in map(move_immediate, kernel.body(f"__ZN{name}9MetaClassC2Ev")) if m and m[0] == 3]
    if len(found) != 1:
        raise RuntimeError(f"Wi-Fi ABI: no size in the metaclass of {name}")
    return found[0]


def message_sizes(kernel: Kernel, decode_pointer) -> dict[int, set[int]]:
    """Message number -> sizes, from every IO80211Controller::postMessage(interface, number, data, size, bool) and
    IO80211SkywalkInterface::postMessage(number, data, size, bool)."""
    post = {kernel.symbols[f"__ZN17IO80211Controller{n}EP23IO80211SkywalkInterfacejPvmb"]: (2, 4)
            for n in ("11postMessage", "15postMessageSync")}
    post[kernel.symbols["__ZN23IO80211SkywalkInterface11postMessageEjPvmb"]] = (1, 3)
    code, stubs = kernel.code, {}

    def target(index: int) -> int:
        """Address of a called function, also when the call goes through a stub: ADRP, ADD or LDR, ..."""
        if index not in stubs:
            va = stubs[index] = kernel.code_va + 4 * index
            if 0 <= index < len(code) - 1 and code[index] & 0x9F000000 == 0x90000000:
                pages = (code[index] >> 5 & 0x7FFFF) << 2 | code[index] >> 29 & 3
                at = (va & ~0xFFF) + ((pages - ((pages >> 20) << 21)) << 12)
                offset = code[index + 1] >> 10 & 0xFFF
                if code[index + 1] & 0xFFC00000 == 0xF9400000:
                    offset *= 8
                if 0 <= at + offset - VIRT_BASE <= len(kernel.raw) - 8:
                    stubs[index] = decode_pointer(struct.unpack_from("<Q", kernel.raw, at + offset - VIRT_BASE)[0])
        return stubs[index]

    sizes: dict[int, set[int]] = {}
    for i, insn in enumerate(code):
        if insn >> 26 not in (0x25, 5) or (registers := post.get(target(branch_target(i, insn)))) is None:
            continue
        args: dict[int, int] = {}
        for j in range(i - 1, max(i - 40, 0), -1):
            if code[j] >> 26 == 0x25:
                break
            if (move := move_immediate(code[j])) and move[0] in registers:
                args.setdefault(*move)
        if len(args) == 2:
            number, size = (args[r] for r in registers)
            sizes.setdefault(number, set()).add(size)
    return sizes


def check(raw: bytes, symbols: Symbols, vtable, decode_pointer, slots: dict[str, int]) -> list[tuple[str, int]]:
    """Check everything and return the constants for the generated header. vtable(class) returns the names per slot."""
    kernel = Kernel(raw, symbols)
    problems: list[str] = []
    out: list[tuple[str, int]] = []

    def find(cls: str, part: str) -> int:
        found = [i for i, names in enumerate(vtable(cls)) if any(part in n for n in names)]
        if len(found) != 1:
            raise RuntimeError(f"Wi-Fi ABI: {part} is at {found} in the vtable of {cls}")
        return found[0]

    for name, cls, part, expected in WIFI_SLOTS:
        slot = find(cls, part)
        if slot != expected:  # not wrong in itself, but nobody has looked at such a kernel
            problems.append(f"{name}: slot {slot}, examined with {expected}")
        out.append((name, slot))
    slots = slots | dict(out)
    for cls, part, name in SAME_SLOTS:
        if find(cls, part) != slots[name]:
            problems.append(f"{cls} has {part} at {find(cls, part)}, not at {name} = {slots[name]}")

    station = vtable("20IO80211InfraProtocol")
    for name, cls, part, expected in WIFI_SLOTS:  # Our class derives from this one, not from Apple's driver.
        if cls == INFRA and not any(part in n or n == "___cxa_pure_virtual" for n in station[expected]):
            problems.append(f"IO80211InfraProtocol has {station[expected]} at {name} = {expected}")
    pure = [i for i, names in enumerate(station) if "___cxa_pure_virtual" in names]
    if pure != list(range(FIRST_REQUEST[1], len(station))):
        problems.append(f"IO80211InfraProtocol: the pure virtual functions are not {FIRST_REQUEST[1]} to the end")
    out.append(FIRST_REQUEST)
    controller = {i for i, names in enumerate(vtable("17IO80211Controller")) if "___cxa_pure_virtual" in names}
    missing = controller - {v for k, v in slots.items() if k.startswith("kSlotWifiCtl")}
    if missing:
        problems.append(f"IO80211Controller has pure virtual functions that the driver does not have: {sorted(missing)}")

    for name, cls, expected in CLASS_SIZES:
        if (size := class_size(kernel, cls)) != expected:
            problems.append(f"{cls} has {size:#x} bytes, not {expected:#x}")
        out.append((name, expected))
    messages = message_sizes(kernel, decode_pointer)
    for name, number, expected in MESSAGE_SIZES:
        # AppleBCMWLANCore::watchdog also sends the first 8 bytes of message 0x37.
        if expected not in messages.get(number, set()) or max(messages[number]) != expected:
            problems.append(f"message {number:#x} has {sorted(messages.get(number, set()))} bytes, not {expected}")
        out.append((name, expected))
    for name, function, expected in REQUEST_SIZES:
        held = {m[1] for m in map(move_immediate, kernel.body(function)) if m}
        held |= {i >> 10 & 0xFFF for i in kernel.body(function) if i & 0x7F00001F == 0x7100001F}  # CMP
        if expected not in held:
            problems.append(f"{function} does not handle {expected} bytes")
        out.append((name, expected))
    for function, expected in AUDITED.items():
        if (actual := fingerprint(kernel.body(function))) != expected:
            problems.append(f"{function} is not the one that was examined ({actual}, not {expected})")
    if problems:
        raise RuntimeError("Wi-Fi ABI: this kernel differs from the examined one:\n  " + "\n  ".join(problems))
    return out


def synthetic() -> list[tuple[str, int]]:
    """The same constants without a kernelcache."""
    return ([(name, slot) for name, _, _, slot in WIFI_SLOTS] + [FIRST_REQUEST] +
            [(name, size) for name, _, size in (*CLASS_SIZES, *MESSAGE_SIZES, *REQUEST_SIZES)])


if __name__ == "__main__":
    import gen_vma2_kpi

    path = Path(sys.argv[1])
    reference = Kernel(path.read_bytes(), gen_vma2_kpi.load_symbols(path)[0])
    for symbol in AUDITED:
        print(f'    "{symbol}": "{fingerprint(reference.body(symbol))}",')
