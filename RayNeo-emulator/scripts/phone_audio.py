"""HFP Audio Gateway and HCI synchronous PCM path for the virtual phone."""
import asyncio
from contextlib import suppress
from pathlib import Path

from bumble import hci, hfp, rfcomm


class GlassesAudioGateway(hfp.AgProtocol):
    """Accept both CR- and CRLF-terminated commands, including split RFCOMM frames."""
    def _read_at(self, data):
        if not hasattr(self, '_partial'): self._partial = bytearray()
        self._partial.extend(data)
        while (end := self._partial.find(b'\r')) != -1:
            line = self._partial[:end].strip(b'\n')
            del self._partial[:end + 1]
            if not line: continue
            try:
                super()._read_at(line + b'\r')
            except (UnicodeDecodeError, hfp.HfpProtocolError):
                # Reject just the unsupported command. Leaving it in Bumble's
                # read_buffer blocks later ATA/CHUP commands on the same DLC.
                self.read_buffer.clear()
                self.send_error()
        if len(self._partial) > 4096:
            self._partial.clear(); self.send_error()

    def _on_cops(self, mode, format_):
        if mode == b'3' and format_ == b'0': self.send_ok()
        else: self.send_error()

    def _on_cops_read(self):
        self.send_response('+COPS: 0,0,"Virtual"'); self.send_ok()

    def _on_cnum(self):
        self.send_response('+CNUM: ,"+12025550125",145,,4'); self.send_ok()

    def _on_clcc(self):
        super()._on_clcc()
        if self.calls and self.calls[0].status == hfp.CallInfoStatus.ACTIVE:
            self.emit('active_call_observed')


class PhoneAudio:
    def __init__(self, phone, run: Path, record):
        self.phone, self.run, self.record = phone, run, record
        self.protocol = self.sco = self.sender = None
        self.notification = None
        self.recording = None
        self.acl = self.mux = None
        self.slc_ready = asyncio.Event()
        self.call_observed = asyncio.Event()
        self.sco_opened = asyncio.Event()
        self.config = hfp.AgConfiguration([], [factory() for factory in (
            hfp.AgIndicatorState.service, hfp.AgIndicatorState.call, hfp.AgIndicatorState.callsetup,
            hfp.AgIndicatorState.callheld, hfp.AgIndicatorState.signal, hfp.AgIndicatorState.roam,
            hfp.AgIndicatorState.battchg)], [], [], [hfp.AudioCodec.CVSD])
        for indicator in self.config.supported_ag_indicators:
            indicator.current_status = {hfp.AgIndicator.SERVICE: 1, hfp.AgIndicator.SIGNAL: 4,
                                        hfp.AgIndicator.BATTERY_CHARGE: 5}.get(indicator.indicator, 0)
        self.server = rfcomm.Server(phone)
        channel = self.server.listen(self.accept)
        phone.sdp_service_records[0x10001] = hfp.make_ag_sdp_records(0x10001, channel, self.config)
        self.parameters = hfp.ESCO_PARAMETERS[hfp.DefaultCodecParameters.ESCO_CVSD_S1].asdict()
        phone.on('sco_connection', self.synchronous_link)

    async def connect_handsfree(self, acl, mux):
        # Android can initiate the HFP service-level connection after bonding.
        # Reuse the SPP multiplexer; the headset will send AT+BRSF on this DLC.
        self.acl, self.mux = acl, mux
        if self.protocol is not None: return
        service = await hfp.find_hf_sdp_record(acl)
        if service and self.protocol is None:
            self.accept(await mux.open_dlc(service[0]))

    def accept(self, dlc):
        ag = GlassesAudioGateway(dlc, self.config)
        self.protocol = ag
        def ready():
            self.slc_ready.set(); self.record('hfp_ready')
        ag.on('slc_complete', ready)
        ag.on('active_call_observed', self.call_observed.set)
        ag.on('answer', self.answer)
        ag.on('hang_up', self.hang_up)
        dlc.on('close', lambda: self._closed(ag))
        # Bumble 0.0.236 acknowledges peer DISC but leaves its DLC in CONNECTED
        # state. Stock StrixOS releases idle HFP while keeping the SPP mux open.
        acknowledge = dlc.on_disc_frame
        def peer_closed(frame):
            acknowledge(frame)
            dlc.multiplexer.on_dlc_disconnection(dlc)
            dlc.abort()
        dlc.on_disc_frame = peer_closed

    def _closed(self, ag):
        if self.protocol is ag:
            self.protocol = None
            self.slc_ready.clear()
            self.record('hfp_disconnected')

    def ring(self):
        ag = self.protocol
        if ag is None or ag.calls:
            self.record('call_unavailable'); return
        number = '+12025550124'
        self.call_observed.clear()
        self.sco_opened.clear()
        ag.calls.append(hfp.CallInfo(1, hfp.CallInfoDirection.MOBILE_TERMINATED_CALL,
            hfp.CallInfoStatus.INCOMING, hfp.CallInfoMode.VOICE, hfp.CallInfoMultiParty.NOT_IN_CONFERENCE,
            number=number, type=145))
        ag.update_ag_indicator(hfp.AgIndicator.CALL_SETUP, 1)
        ag.send_ring()
        if ag.cli_notification_enabled: ag.send_cli_notification(hfp.CallLineIdentification(number, 145))
        self.record('ringing')

    async def incoming_call(self):
        try:
            if self.protocol is None and self.acl:
                await asyncio.wait_for(self.connect_handsfree(self.acl, self.mux), 15)
            if self.protocol is None:
                self.record('call_unavailable'); return
            await asyncio.wait_for(self.slc_ready.wait(), 15)
            self.ring()
        except (TimeoutError, ValueError) as error:
            self.record('call_unavailable', message=str(error))

    def answer(self):
        ag = self.protocol
        if not ag or not ag.calls or ag.calls[0].status != hfp.CallInfoStatus.INCOMING: return
        ag.calls[0].status = hfp.CallInfoStatus.ACTIVE
        ag.update_ag_indicator(hfp.AgIndicator.CALL, 1)
        ag.update_ag_indicator(hfp.AgIndicator.CALL_SETUP, 0)
        self.record('call_active')
        acl = ag.dlc.multiplexer.l2cap_channel.connection
        asyncio.create_task(self.start_sco(acl.handle))

    async def start_sco(self, handle):
        try:
            # The HFP indicators travel over RFCOMM. Let the hands-free host
            # process the active call before sending the independent eSCO request.
            ag = self.protocol
            try: await asyncio.wait_for(self.call_observed.wait(), 1.5)
            except TimeoutError: pass  # CLCC polling is optional for an HF
            if ag is not self.protocol or not ag or not ag.calls: return
            await self.phone.send_async_command(hci.HCI_Enhanced_Setup_Synchronous_Connection_Command(
                connection_handle=handle, **self.parameters))
            await asyncio.wait_for(self.sco_opened.wait(), 15)
        except TimeoutError:
            if self.protocol and self.protocol.calls: self.record('call_audio_unavailable')
        except Exception as error:
            self.record('call_audio_unavailable', message=str(error))

    def hang_up(self):
        ag = self.protocol
        if ag:
            ag.calls.clear(); ag.update_ag_indicator(hfp.AgIndicator.CALL_SETUP, 0)
            ag.update_ag_indicator(hfp.AgIndicator.CALL, 0)
        if self.sco: asyncio.create_task(self.sco.disconnect())
        elif ag: self.record('hfp_ready')

    def synchronous_link(self, link):
        self.sco = link
        self.sco_opened.set()
        # The HCI data paths were configured for 16-bit linear PCM, 8 kHz
        # mono. Only received samples are written to the Mac speaker queue.
        speaker = (self.run / 'phone-speaker.raw').open('ab', buffering=0)
        def received(packet):
            pcm = packet.data
            if packet.packet_status != 0 or len(pcm) % 2: return
            speaker.write(b''.join(pcm[i:i+2] * 12 for i in range(0, len(pcm), 2)))
        link.sink = received
        mic = self.run / 'phone-mic.raw'
        self.sender = asyncio.create_task(self.send_microphone(link, mic, mic.stat().st_size if mic.exists() else 0))
        self.record('sco_connected', handle=link.handle)
        def disconnected(reason):
            self.sender.cancel(); speaker.close(); self.sco = None
            self.record('sco_disconnected', reason=int(reason))
        link.on('disconnection', disconnected)

    async def send_microphone(self, link, mic, cursor):
        size = min(240, max(2, link.tx_packet_length or 48)) & ~1
        while True:
            await asyncio.sleep(size / 16000)
            pcm = b''
            if mic.exists():
                with mic.open('rb') as source:
                    source.seek(cursor)
                    data = source.read(size * 2)
                consumed = len(data) & ~3
                cursor += consumed
                pcm = b''.join(data[i:i+2] for i in range(0, consumed, 4))
            self.phone.host.send_hci_packet(hci.HCI_SynchronousDataPacket(link.handle,
                hci.HCI_SynchronousDataPacket.Status.CORRECTLY_RECEIVED_DATA, size, pcm.ljust(size, b'\0')))

    async def commands(self):
        path = self.run / 'phone-command'
        while True:
            await asyncio.sleep(.1)
            with suppress(FileNotFoundError):
                command = path.read_text().strip(); path.unlink()
                if command == 'ring': await self.incoming_call()
                elif command == 'answer': self.answer()
                elif command == 'hangup': self.hang_up()
                elif command == 'notify' and self.notification: self.notification()
                elif command in ('record', 'stop-record') and self.recording: self.recording(command == 'record')
