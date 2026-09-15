/*
 * rt950.js - talking to an RT-950 Pro from a browser over Web Bluetooth.
 *
 * WHAT THIS IS
 *
 * The transport and protocol layer for the config tool. It is a direct port of
 * tools/firmware_upload_ble.py and src/app/cps.c, deliberately: those two are
 * the known-good description of this link, and a second, subtly different
 * implementation would be a second thing to debug.
 *
 * WHERE IT RUNS
 *
 * Web Bluetooth is Chrome, Edge and Chrome for Android. It is NOT in Safari on
 * any platform, so this does not work on an iPhone or iPad in any browser --
 * every iOS browser is Safari's engine underneath. Android phones are fine,
 * which is what makes the mobile layout worth having. It also requires a
 * secure context: https, or localhost.
 *
 * THE LINK
 *
 * The BLE module is a transparent UART bridge. It forwards nothing until its
 * authentication exchange has run, and byte 4 of that exchange's 20 byte
 * serial selects the module's UART rate. Selector 2 is 115200, which is what
 * the radio's USART1 is set to. The documented mapping says 6; the documented
 * mapping is wrong, measured on the wire.
 *
 * Writes must be 20 bytes or fewer. That is a hard limit on this link, not a
 * tuning parameter: 32 byte chunks do not fail, they collapse throughput by
 * about twenty times.
 */

const UUID_SERVICE_A = 0x00ff;   /* module with the ff31/ff32 pair */
const UUID_SERVICE_B = 0xffe0;   /* module with only ffe1 */

const UUID_DATA_PREFERRED = '0000ff32-0000-1000-8000-00805f9b34fb';
const UUID_DATA_FALLBACK  = '0000ffe1-0000-1000-8000-00805f9b34fb';
const UUID_CONTROL        = '0000ff31-0000-1000-8000-00805f9b34fb';

const CHUNK = 20;
const PACE_MS = 2;
const ACK = 0x06;

const MODEL_EXPECTED = 'RT-950';

/*
 * The session key table, and how a key is chosen.
 *
 * Both are the OEM's, recovered from its CPS software and reproduced in
 * src/app/cps.c. The host sends "SEND", a selector, and 20 bytes of padding.
 * The selector does not carry the key: it indexes into the padding, and the
 * byte found there indexes this table. So both ends derive the same key from
 * one packet without it ever being transmitted.
 */
const XOR_KEY_TABLE = [
  'BHT ', 'CO 7', 'A ES', ' EIY', 'M PQ', 'XN Y', 'RVB ', ' HQP', 'W RC',
  'MS N', ' SAT', 'K DH', 'ZO R', 'C SL', '6RB ', ' JCG', 'PN V', 'J PK',
  'EK L', 'I LZ',
];

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

export class Rt950 {
  constructor() {
    this.device = null;
    this.dataChar = null;
    this.controlChar = null;
    this.rx = [];
    this.xorKey = null;
    this.identified = false;
    this.model = null;
    this.onLog = () => {};
  }

  log(msg) { this.onLog(msg); }

  /*
   * The chooser is the only way a web page can see a Bluetooth device, and the
   * user picks from it. That is the picker: there is no separate scan list,
   * because the browser will not give a page one.
   *
   * Both service UUIDs are offered because the two module variants in the wild
   * expose different ones, and acceptAllDevices would show every BLE device in
   * range including the fridge.
   */
  async pick() {
    if (!navigator.bluetooth) {
      throw new Error(
        'This browser has no Web Bluetooth. Chrome, Edge, or Chrome on ' +
        'Android will work; Safari and every browser on iOS will not.');
    }

    this.device = await navigator.bluetooth.requestDevice({
      filters: [
        { services: [UUID_SERVICE_A] },
        { services: [UUID_SERVICE_B] },
      ],
      optionalServices: [UUID_SERVICE_A, UUID_SERVICE_B],
    });

    this.device.addEventListener('gattserverdisconnected', () => {
      this.dataChar = null;
      this.identified = false;
      this.log('disconnected');
    });

    return this.device.name || '(unnamed)';
  }

  async connect() {
    const server = await this.device.gatt.connect();
    const services = await server.getPrimaryServices();

    for (const s of services) {
      for (const c of await s.getCharacteristics()) {
        const u = c.uuid.toLowerCase();
        if (u === UUID_DATA_PREFERRED) this.dataChar = c;
        else if (u === UUID_DATA_FALLBACK && !this.dataChar) this.dataChar = c;
        else if (u === UUID_CONTROL) this.controlChar = c;
      }
    }

    if (!this.dataChar)
      throw new Error('no known data characteristic on this device');

    await this.dataChar.startNotifications();
    this.dataChar.addEventListener('characteristicvaluechanged', (e) => {
      const v = new Uint8Array(e.target.value.buffer);
      for (const b of v) this.rx.push(b);
    });

    this.log(`connected, data characteristic ${this.dataChar.uuid}`);
  }

  /*
   * The module's authentication, which is also what sets its UART rate.
   *
   * The returned key is not checked. That check exists so the vendor's phone
   * app can confirm it is talking to a genuine radio; we confirm that from the
   * model string instead, which is the radio answering rather than the module.
   */
  async authenticate(baudSel = 2) {
    if (!this.controlChar) {
      this.log('no control characteristic; module may already be pass-through');
      return;
    }

    const serial = new Uint8Array(20);
    serial.fill(0x3f, 0, 4);
    serial[4] = baudSel;
    for (let i = 5; i < 20; i++) serial[i] = (i * 7) % 99;

    this.rx = [];
    await this.controlChar.writeValue(serial);

    for (let i = 0; i < 30 && this.rx.length < 5; i++) await sleep(100);

    if (this.rx.length >= 5 && this.rx.slice(0, 5).every((b) => b === 0x21))
      this.log(`authenticated, baud selector ${baudSel}`);
    else
      this.log(`authentication unclear: ${JSON.stringify(this.rx.slice(0, 8))}`);

    this.rx = [];
  }

  async write(bytes) {
    for (let i = 0; i < bytes.length; i += CHUNK) {
      await this.dataChar.writeValueWithoutResponse(
        new Uint8Array(bytes.slice(i, i + CHUNK)));
      await sleep(PACE_MS);
    }
  }

  async read(n, timeoutMs = 3000) {
    const deadline = Date.now() + timeoutMs;
    while (this.rx.length < n) {
      if (Date.now() > deadline)
        throw new Error(`timed out waiting for ${n} bytes, got ${this.rx.length}`);
      await sleep(10);
    }
    return this.rx.splice(0, n);
  }

  /*
   * Open a programming session and confirm what is on the other end.
   *
   * The model reply is the gate for anything CHIRP does not already do. A tool
   * that writes vendor specific structures to whatever answered a generic
   * serial handshake will eventually brick something that was not this radio.
   */
  async openSession() {
    this.rx = [];
    await this.write(new TextEncoder().encode('PROGRAMBT9000U'));

    const ack = await this.read(1);
    if (ack[0] !== ACK) throw new Error(`handshake refused (0x${ack[0].toString(16)})`);

    await this.write([0x46]);                    /* 'F' */
    const ident = await this.read(16);

    await this.write([0x4d]);                    /* 'M' */
    const model = await this.read(12);
    this.model = new TextDecoder().decode(new Uint8Array(model)).trim();

    /* Key exchange: selector indexes the padding, the byte there indexes the
     * table. Choosing the selector ourselves keeps a session reproducible. */
    const pkt = new Uint8Array(25);
    pkt.set(new TextEncoder().encode('SEND'), 0);
    const selector = 0x10;                       /* -> index_encry = 1 */
    pkt[4] = selector;
    const keyIdx = 3;
    pkt[5] = keyIdx;                             /* rx_buf[4 + 1] */
    await this.write(Array.from(pkt));

    const keyAck = await this.read(1);
    if (keyAck[0] !== ACK) throw new Error('key exchange refused');

    this.xorKey = new TextEncoder().encode(XOR_KEY_TABLE[keyIdx]);
    this.identified = this.model.startsWith(MODEL_EXPECTED);

    this.log(`session open, identity ${new TextDecoder()
      .decode(new Uint8Array(ident)).replace(/\0+$/, '')}, model "${this.model}"`);

    if (!this.identified)
      this.log(`WARNING: model is "${this.model}", not ${MODEL_EXPECTED}. ` +
               'Vendor specific writes are blocked.');

    return this.identified;
  }

  /*
   * Mirrors cps_xor in src/app/cps.c, skip rules included.
   *
   * A byte is left alone when the key byte is a space, or when the byte is
   * 0x00, 0xFF, equal to the key byte, or its complement. Those rules are not
   * decoration: applying the XOR unconditionally corrupts exactly the bytes a
   * flash image is mostly made of.
   *
   * They also fail quietly when missed. The first table entry used here has a
   * space at index 0, so a plain XOR flipped the case of every fourth
   * character and the zone names came back as "zonethreE" -- which reads as a
   * font or case bug rather than a decryption one.
   */
  xor(buf) {
    if (!this.xorKey) return buf;
    const out = new Uint8Array(buf.length);
    for (let i = 0; i < buf.length; i++) {
      const k = this.xorKey[i % 4];
      const b = buf[i];
      out[i] = (k === 0x20 || b === 0x00 || b === 0xff ||
                b === k || b === (k ^ 0xff)) ? b : (b ^ k);
    }
    return out;
  }

  /* read  in {0x52, ah, am, al, len}  out same then len bytes */
  async readFlash(addr, len) {
    await this.write([0x52, (addr >> 16) & 0xff, (addr >> 8) & 0xff,
                      addr & 0xff, len]);
    const echo = await this.read(5);
    if (echo[0] !== 0x52) throw new Error('read not echoed');
    return this.xor(new Uint8Array(await this.read(len)));
  }

  /* write in {0x57, ah, am, al, len, data}  out {0x06} */
  async writeFlash(addr, data) {
    const enc = this.xor(data);
    await this.write([0x57, (addr >> 16) & 0xff, (addr >> 8) & 0xff,
                      addr & 0xff, data.length, ...enc]);
    const ack = await this.read(1, 8000);        /* a sector erase happens here */
    if (ack[0] !== ACK) throw new Error('write refused');
  }

  async endSession() {
    try { await this.write([0x45]); } catch { /* the radio may already be gone */ }
    this.identified = false;
  }
}

/* ---- channel records ----------------------------------------------------
 *
 * 32 bytes each at CHANNEL_BASE + n * 32, matching src/app/channel.c. The
 * frequency is packed BCD stored least significant byte first: the decoder and
 * the encoder here share one definition for that reason, because when they
 * were written separately they shared a byte order mistake and a round trip
 * test passed while both directions were wrong.
 */

export const CHANNEL_BASE = 0x000000;
export const CHANNEL_SIZE = 32;
export const CHANNEL_COUNT = 990;
export const CHANNEL_NAME_LEN = 12;

const OFF = {
  RX_FREQ: 0, TX_FREQ: 4, RX_TONE_IDX: 8, RX_TONE_TYPE: 9,
  TX_TONE_IDX: 10, TX_TONE_TYPE: 11, FLAGS1: 13, MOD_FLAGS: 14,
  SCAN_FLAGS: 15, SQUELCH: 16, NAME: 20,
};

function bcdToHz(b) {
  let hz = 0;
  for (let i = 3; i >= 0; i--)
    hz = hz * 100 + ((b[i] >> 4) * 10 + (b[i] & 0x0f));
  return hz * 10;
}

function hzToBcd(hz) {
  const out = new Uint8Array(4);
  let v = Math.round(hz / 10);
  for (let i = 0; i < 4; i++) {
    const pair = v % 100;
    out[i] = ((Math.floor(pair / 10) << 4) | (pair % 10)) & 0xff;
    v = Math.floor(v / 100);
  }
  return out;
}

export function decodeChannel(raw) {
  if (raw[0] === 0xff) return null;              /* empty slot */

  const name = Array.from(raw.slice(OFF.NAME, OFF.NAME + CHANNEL_NAME_LEN))
    .map((c) => (c === 0 || c === 0xff ? ' ' : String.fromCharCode(c)))
    .join('').replace(/\s+$/, '');

  return {
    rxHz: bcdToHz(raw.slice(OFF.RX_FREQ, OFF.RX_FREQ + 4)),
    txHz: bcdToHz(raw.slice(OFF.TX_FREQ, OFF.TX_FREQ + 4)),
    ctcssRx: raw[OFF.RX_TONE_TYPE] === 1 ? raw[OFF.RX_TONE_IDX] : null,
    ctcssTx: raw[OFF.TX_TONE_TYPE] === 1 ? raw[OFF.TX_TONE_IDX] : null,
    power: raw[OFF.FLAGS1] & 0x03,
    wide: (raw[OFF.FLAGS1] >> 2) & 1,
    scanAdd: (raw[OFF.SCAN_FLAGS] >> 2) & 1,
    squelch: raw[OFF.SQUELCH] & 0x0f,
    name,
  };
}

export function encodeChannel(ch) {
  const raw = new Uint8Array(CHANNEL_SIZE);
  raw.set(hzToBcd(ch.rxHz), OFF.RX_FREQ);
  raw.set(hzToBcd(ch.txHz || ch.rxHz), OFF.TX_FREQ);

  raw[OFF.RX_TONE_IDX]  = ch.ctcssRx ?? 0xff;
  raw[OFF.RX_TONE_TYPE] = ch.ctcssRx == null ? 0 : 1;
  raw[OFF.TX_TONE_IDX]  = ch.ctcssTx ?? 0xff;
  raw[OFF.TX_TONE_TYPE] = ch.ctcssTx == null ? 0 : 1;

  raw[OFF.FLAGS1]     = (ch.power & 3) | ((ch.wide & 1) << 2);
  raw[OFF.SCAN_FLAGS] = (ch.scanAdd & 1) << 2;
  raw[OFF.SQUELCH]    = ch.squelch & 0x0f;

  const nm = (ch.name || '').slice(0, CHANNEL_NAME_LEN);
  for (let i = 0; i < nm.length; i++) raw[OFF.NAME + i] = nm.charCodeAt(i);
  return raw;
}

/* CHIRP interchange. Column names and order are CHIRP's, not ours: the point
 * is that a file this writes opens in CHIRP without a converter. */
export function toChirpCsv(channels) {
  const head = 'Location,Name,Frequency,Duplex,Offset,Tone,rToneFreq,cToneFreq,' +
               'DtcsCode,DtcsPolarity,Mode,TStep,Skip,Comment';
  const TONES = [67.0, 69.3, 71.9, 74.4, 77.0, 79.7, 82.5, 85.4, 88.5, 91.5,
    94.8, 97.4, 100.0, 103.5, 107.2, 110.9, 114.8, 118.8, 123.0, 127.3, 131.8,
    136.5, 141.3, 146.2, 151.4, 156.7, 162.2, 167.9, 173.8, 179.9, 186.2,
    192.8, 203.5, 210.7, 218.1, 225.7, 233.6, 241.8, 250.3];

  const rows = channels.map((ch, i) => {
    if (!ch) return null;
    const mhz = (ch.rxHz / 1e6).toFixed(6);
    const off = ((ch.txHz - ch.rxHz) / 1e6);
    const duplex = off === 0 ? '' : (off > 0 ? '+' : '-');
    const tone = ch.ctcssTx != null ? 'Tone' : '';
    const rt = TONES[ch.ctcssRx ?? 0] ?? 88.5;
    const ct = TONES[ch.ctcssTx ?? 0] ?? 88.5;
    return [i + 1, ch.name, mhz, duplex, Math.abs(off).toFixed(6), tone,
            rt.toFixed(1), ct.toFixed(1), '023', 'NN',
            ch.wide ? 'FM' : 'NFM', '12.50', '', ''].join(',');
  }).filter(Boolean);

  return [head, ...rows].join('\n');
}
