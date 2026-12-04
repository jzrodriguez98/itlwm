// -btleadvirklist (experimental; Tahoe, Sequoia and Sonoma): the paired devices' identity keys (IRKs) reach the controller.
//
// On a real Mac, bluetoothd gives each paired LE device's IRK to its Broadcom controller with the vendor command
// 0xFCE9 ("LE meta", sub-op 0x02 add, 0x03 remove, 0x04 clear), and the controller then recognises an iPhone
// behind its private address, so a connect to the iPhone's identity address (Instant Hotspot's BLE link) works.
// bluetoothd treats an Intel controller as THIRD_PARTY_DONGLE: its vendor table stays empty and the add, remove
// and clear wrappers return 0xE11 without sending anything. With this flag, IntelBTPatcherPatches.hpp's irkList patches
// point those three wrappers at the Broadcom functions, and IntelBTPatcher translates the 0xFCE9 commands into the
// standard ones the Intel controller knows: LE Add/Remove/Clear Resolving List (0x2027/0x2028/0x2029) and, once
// the first device is in the list, LE Set Address Resolution Enable (0x202d). The vendor command itself never
// reaches the controller: its request carries HCI_Read_Local_Version_Information (0x1001) instead, whose Command
// Complete is rewritten into the 0xFCE9 one bluetoothd waits for. Payloads (bluetoothd 25G241 _BCM_LEMetaAddIrk
// 0x1001a835a, _BCM_LEMetaRemoveIrk 0x1001a85b3, _BCM_LEMetaClearIrk 0x1001a876a; addresses already reversed into
// HCI byte order by bluetoothd):
//   add    FCE9 len=24: 02 | IRK[16] | type | addr[6]
//   remove FCE9 len=8:  03 | type | addr[6]
//   clear  FCE9 len=1:  04
// Kernel-free: tests/btleadv_irk.cpp includes this header on the host.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace BTLEAdv {

enum : uint16_t { kOpVendorLeMeta = 0xfce9, kOpReadLocalVersion = 0x1001, kOpResolvingAdd = 0x2027,
                  kOpResolvingRemove = 0x2028, kOpResolvingClear = 0x2029, kOpResolutionEnable = 0x202d,
                  kOpHciReset = 0x0c03 };
enum : uint8_t { kIrkSubAdd = 0x02, kIrkSubRemove = 0x03, kIrkSubClear = 0x04 };
enum : uint8_t { kEvtCommandComplete = 0x0e };
// What a vendor command became. kind 0: not one of ours (forward unchanged).
enum : uint8_t { kIrkNone = 0, kIrkAdd = 1, kIrkRemove = 2, kIrkClear = 3, kIrkUnknown = 4 };

struct IrkTranslation {
    uint8_t kind;
    uint8_t command[3 + 39];    // the standard command, HCI layout: opcode (LE), length, parameters
    size_t length;              // 0 for kIrkUnknown (nothing to send)
};

inline uint16_t hciOpcode(const uint8_t *cmd, size_t len) { return len >= 2 ? uint16_t(cmd[0] | cmd[1] << 8) : 0; }

// Translates one HCI command from bluetoothd. Anything that isn't a complete 0xFCE9 IRK sub-op is kIrkNone, except
// a 0xFCE9 with another sub-op or a short payload, which is kIrkUnknown: it must not reach the Intel controller
// either (0xFCxx is Intel's own vendor range), and bluetoothd gets an "unsupported" completion for it.
inline IrkTranslation translateIrkCommand(const uint8_t *cmd, size_t len) {
    IrkTranslation t {};
    if (!cmd || len < 3 || hciOpcode(cmd, len) != kOpVendorLeMeta)
        return t;
    const size_t plen = cmd[2];
    t.kind = kIrkUnknown;
    if (plen < 1 || len < 3 + plen)
        return t;
    const uint8_t *p = cmd + 3;
    switch (p[0]) {
    case kIrkSubAdd:
        if (plen != 24)
            return t;
        // LE Add Device To Resolving List: peer identity type, peer identity address, peer IRK, local IRK.
        // The local IRK stays zero: the Mac's own address handling is bluetoothd's, unchanged.
        t.command[0] = uint8_t(kOpResolvingAdd & 0xff);
        t.command[1] = uint8_t(kOpResolvingAdd >> 8);
        t.command[2] = 39;
        t.command[3] = p[17] ? 1 : 0;
        memcpy(t.command + 4, p + 18, 6);
        memcpy(t.command + 10, p + 1, 16);
        memset(t.command + 26, 0, 16);
        t.length = 3 + 39;
        t.kind = kIrkAdd;
        return t;
    case kIrkSubRemove:
        if (plen != 8)
            return t;
        t.command[0] = uint8_t(kOpResolvingRemove & 0xff);
        t.command[1] = uint8_t(kOpResolvingRemove >> 8);
        t.command[2] = 7;
        t.command[3] = p[1] ? 1 : 0;
        memcpy(t.command + 4, p + 2, 6);
        t.length = 3 + 7;
        t.kind = kIrkRemove;
        return t;
    case kIrkSubClear:
        if (plen != 1)
            return t;
        t.command[0] = uint8_t(kOpResolvingClear & 0xff);
        t.command[1] = uint8_t(kOpResolvingClear >> 8);
        t.command[2] = 0;
        t.length = 3;
        t.kind = kIrkClear;
        return t;
    default:
        return t;
    }
}

// The command sent in the vendor command's place, and the Command Complete bluetoothd gets back for it.
static const uint8_t kIrkMarker[3] = {uint8_t(kOpReadLocalVersion & 0xff), uint8_t(kOpReadLocalVersion >> 8), 0};

// If event is the Command Complete of the marker, rewrites it in place into 0xFCE9's with the given status,
// sets *matched (if non-null) to true, and returns the new length (6); otherwise returns length unchanged.
// num_hci_command_packets is kept.
inline size_t rewriteIrkMarker(uint8_t *event, size_t length, uint8_t status, bool *matched = nullptr) {
    if (matched)
        *matched = false;
    if (!event || length < 6 || event[0] != kEvtCommandComplete || event[1] < 4)
        return length;
    if (uint16_t(event[3] | event[4] << 8) != kOpReadLocalVersion)
        return length;
    event[1] = 4;
    event[3] = uint8_t(kOpVendorLeMeta & 0xff);
    event[4] = uint8_t(kOpVendorLeMeta >> 8);
    event[5] = status;
    if (matched)
        *matched = true;
    return 6;
}

// The status of a Command Complete for one of the standard commands this sends, or -1.
inline int irkCompletionStatus(const uint8_t *event, size_t length, uint16_t opcode) {
    if (!event || length < 6 || event[0] != kEvtCommandComplete || event[1] < 4)
        return -1;
    return uint16_t(event[3] | event[4] << 8) == opcode ? event[5] : -1;
}

}  // namespace BTLEAdv
