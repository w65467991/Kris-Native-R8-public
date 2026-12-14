"""BES controller H4 packets over a RootCanal link."""


class ConnectionEvents:
    def __init__(self):
        self.enhanced_v2 = False
        self.le_handles = set()

    def command(self, packet):
        if packet == b'\x01\x03\x0c\x00':  # Reset
            self.enhanced_v2 = False
            self.le_handles.clear()
        if len(packet) == 12 and packet[:4] == b'\x01\x01\x20\x08':  # LE Set Event Mask
            self.enhanced_v2 = bool(packet[9] & 1)  # bit 40
            if self.enhanced_v2:
                mask = int.from_bytes(packet[4:], 'little')
                # RootCanal supplies 0x0a and the matching 0x12 for an advertising set.
                mask |= (1 << (0x0a - 1)) | (1 << (0x12 - 1))
                return packet[:4] + mask.to_bytes(8, 'little')
        return packet

    def event(self, packet):
        if len(packet) >= 7 and packet[:2] == b'\x04\x05' and packet[3] == 0:
            self.le_handles.discard(int.from_bytes(packet[4:6], 'little') & 0xfff)
        if (len(packet) >= 7 and packet[:2] == b'\x04\x3e'
                and packet[3] in (0x01, 0x0a, 0x29) and packet[4] == 0):
            self.le_handles.add(int.from_bytes(packet[5:7], 'little') & 0xfff)
        if not self.enhanced_v2 or packet[:2] != b'\x04\x3e':
            return packet
        if len(packet) == 34 and packet[2:4] == b'\x1f\x0a':
            return b'\x04\x3e\x22\x29' + packet[4:] + b'\xff\xff\xff'
        # RootCanal currently emits 0x0a after the mask adjustment, but a legacy report
        # can also be promoted. Its wire data contain neither of the two RPAs.
        if len(packet) == 22 and packet[2:4] == b'\x13\x01':
            return b'\x04\x3e\x22\x29' + packet[4:15] + bytes(12) + packet[15:] + b'\xff\xff\xff'
        return packet

    def acl(self, packet):
        # BTC 0x60445a10–0x60445a22 reports an LE start as PB=2.
        # RootCanal can report a start as PB=0. PB=1 continues either way.
        if (len(packet) >= 5 and packet[0] == 2 and packet[2] & 0x30 == 0
                and (int.from_bytes(packet[1:3], 'little') & 0xfff) in self.le_handles):
            return packet[:2] + bytes([packet[2] | 0x20]) + packet[3:]
        return packet
