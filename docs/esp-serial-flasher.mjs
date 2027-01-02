// Standalone, dependency-free Web Serial ROM/stub flasher for the four supported Espressif targets:
// ESP32, ESP32-C3, ESP32-C6, and ESP32-S3, using pinned official esp-flasher-stub v2.2.0 payloads
// (Apache-2.0 OR MIT). Protocol constants and register layouts follow Espressif's ROM/stub
// bootloader protocol and ESP-IDF v6.1.1.

export const SLIP_END = 0xc0;
export const SLIP_ESC = 0xdb;
export const SLIP_ESC_END = 0xdc;
export const SLIP_ESC_ESC = 0xdd;

export const DEFAULT_BAUD_RATE = 115200;
export const DEFAULT_SERIAL_BUFFER_SIZE = 0x10000;
export const ESP_FLASH_WRITE_SIZE = 0x4000;
export const ESP_ROM_RAM_BLOCK = 0x1800;
export const ESP_USB_OTG_RAM_BLOCK = 0x800;
export const ESP_CHECKSUM_MAGIC = 0xef;
export const ESP_FLASHER_STUB_VERSION = "2.2.0";

export const ESP_MEM_BEGIN = 0x05;
export const ESP_MEM_END = 0x06;
export const ESP_MEM_DATA = 0x07;
export const ESP_SYNC = 0x08;
export const ESP_WRITE_REG = 0x09;
export const ESP_READ_REG = 0x0a;
export const ESP_FLASH_DEFL_BEGIN = 0x10;
export const ESP_FLASH_DEFL_DATA = 0x11;
export const ESP_FLASH_DEFL_END = 0x12;
export const ESP_SPI_FLASH_MD5 = 0x13;
export const ESP_GET_SECURITY_INFO = 0x14;
export const ESP_ERASE_FLASH = 0xd0;
export const ESP_READ_FLASH = 0xd2;

export const ROM_INVALID_RECV_MSG = 0x05;
export const CHIP_DETECT_MAGIC_REG_ADDR = 0x40001000;

export const USB_VID_ESPRESSIF = 0x303a;
export const USB_PID_JTAG_SERIAL = 0x1001;

const SPI_CMD_OFFSET = 0x00;
const SPI_ADDR_OFFSET = 0x04;
const SPI_CMD_USR = 1 << 18;
const SPI_USR_COMMAND = 1 << 31;
const SPI_USR_MISO = 1 << 28;
const SPI_FLASH_RDID = 0x9f;
const SECURITY_FLAG_SECURE_DOWNLOAD = 1 << 2;

const DEFAULT_TIMEOUT_MS = 3000;
const SYNC_TIMEOUT_MS = 100;
const ERASE_WRITE_TIMEOUT_PER_MB_MS = 40000;
const MD5_TIMEOUT_PER_MB_MS = 8000;
const CHIP_ERASE_TIMEOUT_MS = 120000;
const FLASH_READ_TIMEOUT_MS = 100000;
const READ_ERROR_DRAIN_IDLE_MS = 50;
const READ_ERROR_DRAIN_MAX_MS = 250;
const WRITE_BLOCK_ATTEMPTS = 3;
const WRITE_BLOCK_RETRY_DELAY_MS = 150;
const DEFAULT_RELEASE_TIMEOUT_MS = 2000;
const MAX_BANNER_BYTES = 4096;
const MAX_SLIP_FRAME_BYTES = 256 * 1024;
const MAX_STUB_JSON_BYTES = 256 * 1024;
const COMPRESSION_CHUNK_BYTES = 0x10000;
const RECOVERABLE_SERIAL_ERRORS = new Set([
  "BufferOverrunError",
  "FramingError",
  "ParityError",
  "BreakError"
]);
const NON_RETRYABLE_BLOCK_ERRORS = new Set([
  "AbortError",
  "SerialReadError",
  "NetworkError",
  "RomInvalidCommandError",
  "StubRequiredError"
]);

export const DETECTED_FLASH_SIZES = Object.freeze({
  0x12: "256KB",
  0x13: "512KB",
  0x14: "1MB",
  0x15: "2MB",
  0x16: "4MB",
  0x17: "8MB",
  0x18: "16MB",
  0x19: "32MB",
  0x1a: "64MB",
  0x1b: "128MB",
  0x1c: "256MB",
  0x20: "64MB",
  0x21: "128MB",
  0x22: "256MB",
  0x32: "256KB",
  0x33: "512KB",
  0x34: "1MB",
  0x35: "2MB",
  0x36: "4MB",
  0x37: "8MB",
  0x38: "16MB",
  0x39: "32MB",
  0x3a: "64MB"
});

const MD5_SHIFTS = new Uint8Array([
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
]);
const MD5_K = Uint32Array.from(
  { length: 64 },
  (_, i) => Math.floor(Math.abs(Math.sin(i + 1)) * 0x100000000) >>> 0
);

const textDecoder = new TextDecoder();

function namedError(name, message, options) {
  const error = options ? new Error(message, options) : new Error(message);
  error.name = name;
  return error;
}

function abortError(signal) {
  if (signal?.reason instanceof Error) return signal.reason;
  if (typeof signal?.reason === "string" && signal.reason) return namedError("AbortError", signal.reason);
  return namedError("AbortError", "The serial operation was aborted.");
}

function throwIfAborted(signal) {
  if (signal?.aborted) throw abortError(signal);
}

export function abortableDelay(milliseconds, signal) {
  throwIfAborted(signal);
  return new Promise((resolve, reject) => {
    const onAbort = () => {
      clearTimeout(timer);
      reject(abortError(signal));
    };
    const timer = setTimeout(() => {
      signal?.removeEventListener("abort", onAbort);
      resolve();
    }, milliseconds);
    signal?.addEventListener("abort", onAbort, { once: true });
  });
}

function u16le(value) {
  return [value & 0xff, (value >>> 8) & 0xff];
}

function u32le(value) {
  return [value & 0xff, (value >>> 8) & 0xff, (value >>> 16) & 0xff, (value >>> 24) & 0xff];
}

function readU32le(bytes, offset = 0) {
  return (
    bytes[offset] |
    (bytes[offset + 1] << 8) |
    (bytes[offset + 2] << 16) |
    (bytes[offset + 3] << 24)
  ) >>> 0;
}

function concatBytes(chunks) {
  const total = chunks.reduce((sum, chunk) => sum + chunk.length, 0);
  const out = new Uint8Array(total);
  let cursor = 0;
  for (const chunk of chunks) {
    out.set(chunk, cursor);
    cursor += chunk.length;
  }
  return out;
}

function bytesToHex(bytes) {
  return Array.from(bytes, (byte) => byte.toString(16).padStart(2, "0")).join("");
}

function formatMac(bytes) {
  return bytesToHex(bytes).match(/../g).join(":");
}

function decodeBase64(encoded) {
  if (typeof encoded !== "string" || !encoded.length) {
    throw namedError("StubLoadError", "Stub segment base64 data must be a non-empty string.");
  }
  let binary;
  try {
    binary = atob(encoded);
  } catch (error) {
    throw namedError("StubLoadError", "Stub segment contains invalid base64 data.", { cause: error });
  }
  const out = new Uint8Array(binary.length);
  for (let i = 0; i < binary.length; i++) out[i] = binary.charCodeAt(i);
  return out;
}

function formatHexTrace(bytes) {
  if (bytes.length <= 16) return bytesToHex(bytes);
  return `${bytesToHex(bytes.subarray(0, 16))}... (${bytes.length} bytes)`;
}

function timeoutPerMb(msPerMb, sizeBytes) {
  return Math.max(DEFAULT_TIMEOUT_MS, Math.ceil(msPerMb * (sizeBytes / 1_000_000)));
}

function isUint32(value) {
  return Number.isInteger(value) && value >= 0 && value <= 0xffffffff;
}

export function padTo(bytes, alignment, fill = 0xff) {
  const remainder = bytes.length % alignment;
  if (remainder === 0) return bytes;
  const out = new Uint8Array(bytes.length + (alignment - remainder));
  out.fill(fill);
  out.set(bytes);
  return out;
}

export function checksum(bytes, seed = ESP_CHECKSUM_MAGIC) {
  let value = seed & 0xff;
  for (let i = 0; i < bytes.length; i++) value ^= bytes[i];
  return value & 0xff;
}

// Synchronous RFC 1321 MD5 (Web Crypto omits MD5).
export function md5Bytes(bytes) {
  if (!(bytes instanceof Uint8Array)) throw new TypeError("md5Bytes requires a Uint8Array.");
  const len = bytes.length;
  const paddedLen = (len + 9 + 63) & ~63;
  const buf = new Uint8Array(paddedLen);
  buf.set(bytes);
  buf[len] = 0x80;
  const view = new DataView(buf.buffer);
  view.setUint32(paddedLen - 8, (len << 3) >>> 0, true);
  view.setUint32(paddedLen - 4, (len >>> 29) >>> 0, true);
  let a0 = 0x67452301;
  let b0 = 0xefcdab89;
  let c0 = 0x98badcfe;
  let d0 = 0x10325476;
  const words = new Uint32Array(16);
  for (let offset = 0; offset < paddedLen; offset += 64) {
    for (let i = 0; i < 16; i++) words[i] = view.getUint32(offset + i * 4, true);
    let a = a0;
    let b = b0;
    let c = c0;
    let d = d0;
    for (let i = 0; i < 64; i++) {
      let f;
      let g;
      if (i < 16) { f = (b & c) | (~b & d); g = i; }
      else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
      else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
      else { f = c ^ (b | ~d); g = (7 * i) & 15; }
      const sum = (a + f + MD5_K[i] + words[g]) >>> 0;
      const shift = MD5_SHIFTS[i];
      a = d;
      d = c;
      c = b;
      b = (b + (((sum << shift) | (sum >>> (32 - shift))) >>> 0)) >>> 0;
    }
    a0 = (a0 + a) >>> 0;
    b0 = (b0 + b) >>> 0;
    c0 = (c0 + c) >>> 0;
    d0 = (d0 + d) >>> 0;
  }
  const out = new Uint8Array(16);
  const outView = new DataView(out.buffer);
  outView.setUint32(0, a0, true);
  outView.setUint32(4, b0, true);
  outView.setUint32(8, c0, true);
  outView.setUint32(12, d0, true);
  return out;
}

export function md5Hex(bytes) {
  return bytesToHex(md5Bytes(bytes));
}

function detectPanicMessage(text) {
  const match =
    text.match(/G?uru Meditation Error: (?:Core \d panic'ed \(([a-zA-Z ]*)\))?/) ||
    text.match(/F?atal exception \(\d+\): (?:([a-zA-Z ]*)?.*epc)?/);
  if (!match) return null;
  return match[1] ? `Guru Meditation Error detected (${match[1]})` : "Guru Meditation Error detected";
}

export function slipEncode(payload) {
  let extra = 2;
  for (let i = 0; i < payload.length; i++) {
    if (payload[i] === SLIP_END || payload[i] === SLIP_ESC) extra++;
  }
  const out = new Uint8Array(payload.length + extra);
  let cursor = 0;
  out[cursor++] = SLIP_END;
  for (let i = 0; i < payload.length; i++) {
    const byte = payload[i];
    if (byte === SLIP_END) {
      out[cursor++] = SLIP_ESC;
      out[cursor++] = SLIP_ESC_END;
    } else if (byte === SLIP_ESC) {
      out[cursor++] = SLIP_ESC;
      out[cursor++] = SLIP_ESC_ESC;
    } else {
      out[cursor++] = byte;
    }
  }
  out[cursor] = SLIP_END;
  return out;
}

export class SlipDecoder {
  constructor() {
    this.reset();
  }

  reset() {
    this.frames = [];
    this.current = null;
    this.escaped = false;
    this.banner = [];
    this.error = null;
  }

  flushFrames() {
    this.frames = [];
    this.current = null;
    this.escaped = false;
    this.error = null;
  }

  flushPartial() {
    this.current = null;
    this.escaped = false;
  }

  clearBanner() {
    this.banner = [];
  }

  getBannerText() {
    return this.banner.length ? textDecoder.decode(new Uint8Array(this.banner)) : "";
  }

  recordBannerByte(byte) {
    this.banner.push(byte);
    if (this.banner.length > MAX_BANNER_BYTES) {
      this.banner.splice(0, this.banner.length - MAX_BANNER_BYTES);
    }
  }

  // Returns newly decoded complete frames. Non-SLIP bytes outside a frame are recorded in the
  // banner buffer so callers can either skip boot text during sync or reject framing noise.
  push(chunk, { allowNoise = false } = {}) {
    const produced = [];
    for (let i = 0; i < chunk.length; i++) {
      const byte = chunk[i];
      if (this.current === null) {
        if (byte === SLIP_END) {
          this.current = [];
          this.escaped = false;
        } else {
          this.recordBannerByte(byte);
          if (!allowNoise) {
            for (let j = i + 1; j < chunk.length && chunk[j] !== SLIP_END; j++) {
              this.recordBannerByte(chunk[j]);
            }
            const panic = detectPanicMessage(this.getBannerText());
            const error = namedError(
              "SlipFramingError",
              panic || `Invalid head of packet (0x${byte.toString(16)}): possible serial noise or corruption.`
            );
            this.error = error;
            throw error;
          }
        }
        continue;
      }

      if (this.escaped) {
        this.escaped = false;
        if (byte === SLIP_ESC_END) this.current.push(SLIP_END);
        else if (byte === SLIP_ESC_ESC) this.current.push(SLIP_ESC);
        else if (allowNoise) {
          this.current = byte === SLIP_END ? [] : null;
        } else {
          const error = namedError(
            "SlipFramingError",
            `Invalid SLIP escape byte (0x${byte.toString(16)}).`
          );
          this.current = null;
          this.error = error;
          throw error;
        }
      } else if (byte === SLIP_ESC) {
        this.escaped = true;
        continue;
      } else if (byte === SLIP_END) {
        if (this.current.length > 0) {
          const frame = new Uint8Array(this.current);
          this.frames.push(frame);
          produced.push(frame);
          this.current = null;
        }
        // Keep current = [] on empty delimiters (0xC0 0xC0) so an immediately following frame decodes.
        continue;
      } else {
        this.current.push(byte);
      }

      if (this.current && this.current.length > MAX_SLIP_FRAME_BYTES) {
        this.current = null;
        this.escaped = false;
        const error = namedError(
          "SlipFramingError",
          `SLIP frame exceeded maximum size (${MAX_SLIP_FRAME_BYTES} bytes).`
        );
        if (!allowNoise) {
          this.error = error;
          throw error;
        }
      }
    }
    return produced;
  }

  shiftFrame() {
    return this.frames.length ? this.frames.shift() : null;
  }
}

export function validateStubPayload(stub, chipName) {
  if (!stub || typeof stub !== "object" || Array.isArray(stub)) {
    throw namedError("StubLoadError", `Invalid stub payload for ${chipName}.`);
  }
  if (
    typeof stub.text !== "string" ||
    !stub.text.length ||
    typeof stub.data !== "string" ||
    !stub.data.length ||
    !isUint32(stub.entry) ||
    !isUint32(stub.text_start) ||
    !isUint32(stub.data_start) ||
    (stub.bss_start !== undefined && !isUint32(stub.bss_start))
  ) {
    throw namedError("StubLoadError", `Invalid stub payload for ${chipName}.`);
  }
  return stub;
}

// Fetch the pinned stub JSON relative to this module so Web Serial works on Chrome/Edge 89+
// without requiring import attributes (`with { type: "json" }`).
export async function fetchStubPayload(chip, {
  fetchImpl = globalThis.fetch,
  cryptoImpl = globalThis.crypto,
  baseUrl = import.meta.url,
  signal
} = {}) {
  throwIfAborted(signal);
  if (typeof fetchImpl !== "function") {
    throw namedError("StubLoadError", "fetch() is unavailable to load the flasher stub.");
  }
  if (typeof chip?.stubSha256 !== "string" || !/^[0-9a-f]{64}$/.test(chip.stubSha256)) {
    throw namedError("StubLoadError", `Missing pinned SHA-256 digest for ${chip?.chipName || "unknown chip"} stub.`);
  }
  if (!cryptoImpl?.subtle || typeof cryptoImpl.subtle.digest !== "function") {
    throw namedError("StubLoadError", "Web Crypto SHA-256 is required to verify the flasher stub.");
  }
  const url = new URL(chip.stubPath, baseUrl).href;
  const response = await fetchImpl(url, { signal, redirect: "error" });
  throwIfAborted(signal);
  if (!response || !response.ok) {
    throw namedError("StubLoadError", `Failed to fetch flasher stub for ${chip.chipName} (HTTP ${response?.status ?? "error"}).`);
  }
  if (response.redirected) {
    throw namedError("StubLoadError", `Unexpected redirect while fetching flasher stub for ${chip.chipName}.`);
  }
  if (typeof response.url === "string" && response.url.length > 0 && response.url !== url) {
    throw namedError("StubLoadError", `Unexpected response URL while fetching flasher stub for ${chip.chipName}.`);
  }
  let bytes;
  if (response.body && typeof response.body.getReader === "function") {
    const reader = response.body.getReader();
    const chunks = [];
    let total = 0;
    try {
      while (true) {
        throwIfAborted(signal);
        const { value, done } = await reader.read();
        if (done) break;
        if (!value?.length) continue;
        total += value.length;
        if (total > MAX_STUB_JSON_BYTES) {
          await reader.cancel().catch(() => {});
          throw namedError("StubLoadError", `Invalid flasher stub size for ${chip.chipName}: >${MAX_STUB_JSON_BYTES} bytes.`);
        }
        chunks.push(value);
      }
    } finally {
      try { reader.releaseLock(); } catch (_error) {}
    }
    bytes = concatBytes(chunks);
  } else {
    bytes = new Uint8Array(await response.arrayBuffer());
  }
  throwIfAborted(signal);
  if (bytes.length === 0 || bytes.length > MAX_STUB_JSON_BYTES) {
    throw namedError("StubLoadError", `Invalid flasher stub size for ${chip.chipName}: ${bytes.length} bytes.`);
  }
  const digest = new Uint8Array(await cryptoImpl.subtle.digest("SHA-256", bytes));
  if (bytesToHex(digest) !== chip.stubSha256) {
    throw namedError("StubLoadError", `Flasher stub SHA-256 mismatch for ${chip.chipName}.`);
  }
  let parsed;
  try {
    parsed = JSON.parse(textDecoder.decode(bytes));
  } catch (error) {
    throw namedError("StubLoadError", `Invalid JSON in flasher stub for ${chip.chipName}.`, { cause: error });
  }
  return validateStubPayload(parsed, chip.chipName);
}

async function readMacFromEfuseWords(flasher, { signal } = {}) {
  const low = await flasher.readReg(flasher.chip.macEfuseReg, { signal });
  const high = (await flasher.readReg(flasher.chip.macEfuseReg + 4, { signal })) & 0xffff;
  return formatMac([
    (high >>> 8) & 0xff,
    high & 0xff,
    (low >>> 24) & 0xff,
    (low >>> 16) & 0xff,
    (low >>> 8) & 0xff,
    low & 0xff
  ]);
}

// ESP32 ECO revision bits:
// - Major: EFUSE_BLK0_RDATA3[15], EFUSE_BLK0_RDATA5[20], APB_CTRL_DATE_REG[31] -> v0..v3.
// - Minor: EFUSE_BLK0_RDATA5[25:24] -> .0..3 (ECO3 v3.0/v3.1).
async function readEsp32Revision(flasher, { signal } = {}) {
  const r3 = await flasher.readReg(flasher.chip.efuseBase + 12, { signal });
  const r5 = await flasher.readReg(flasher.chip.efuseBase + 20, { signal });
  const date = await flasher.readReg(flasher.chip.apbCtrlDateReg, { signal });
  const major = ((r3 >>> 15) & 1)
    ? (((r5 >>> 20) & 1) ? (((date >>> 31) & 1) ? 3 : 2) : 1)
    : 0;
  const minor = (r5 >>> 24) & 0x3;
  return { r3, major, minor };
}

async function describeEsp32(flasher, { signal } = {}) {
  const { r3, major, minor } = await readEsp32Revision(flasher, { signal });
  const pkg = ((r3 >>> 9) & 0x7) + (((r3 >>> 2) & 0x1) << 3);
  const names = [
    "ESP32-D0WDQ6", "ESP32-D0WD", "ESP32-D2WD", "",
    "ESP32-U4WDH", "ESP32-PICO-D4", "ESP32-PICO-V3-02"
  ];
  if ((r3 & 1) !== 0) {
    names[0] = "ESP32-S0WDQ6";
    names[1] = "ESP32-S0WD";
  }
  if (major === 3) names[5] = "ESP32-PICO-V3";
  let model = pkg >= 0 && pkg <= 6 && names[pkg] ? names[pkg] : "Unknown ESP32";
  if (major === 3 && (pkg === 0 || pkg === 1)) model += "-V3";
  return `${model} (revision v${major}.${minor})`;
}

// ESP32-C3 major/minor revision fields live in EFUSE_BLOCK1 + 12 (0x60008850) and + 20 (0x60008858).
// Combining both separates v1.0/v1.1 from v0.0-v0.2 cleanly.
async function readEsp32C3Revision(flasher, { signal } = {}) {
  const block1 = flasher.chip.efuseBase + 0x44;
  const r12 = await flasher.readReg(block1 + 12, { signal });
  const r20 = await flasher.readReg(block1 + 20, { signal });
  const major = (r20 >>> 24) & 0x3;
  const minor = (((r20 >>> 23) & 0x1) << 3) + ((r12 >>> 18) & 0x7);
  return { r12, major, minor };
}

async function describeEsp32C3(flasher, { signal } = {}) {
  const { r12, major, minor } = await readEsp32C3Revision(flasher, { signal });
  const pkg = (r12 >>> 21) & 0x7;
  const names = {
    0: "ESP32-C3 (QFN32)",
    1: "ESP8685 (QFN28)",
    2: "ESP32-C3 AZ (QFN32)",
    3: "ESP8686 (QFN24)"
  };
  return `${names[pkg] || "Unknown ESP32-C3"} (revision v${major}.${minor})`;
}

async function readEsp32C6Revision(flasher, { signal } = {}) {
  const r12 = await flasher.readReg(flasher.chip.efuseBase + 0x44 + 12, { signal });
  return {
    r12,
    major: (r12 >>> 22) & 0x3,
    minor: (r12 >>> 18) & 0xf
  };
}

async function describeEsp32C6(flasher, { signal } = {}) {
  const { r12, major, minor } = await readEsp32C6Revision(flasher, { signal });
  const pkg = (r12 >>> 24) & 0x7;
  const names = {
    0: "ESP32-C6 (QFN40)",
    1: "ESP32-C6 (QFN32)"
  };
  return `${names[pkg] || "unknown ESP32-C6"} (revision v${major}.${minor})`;
}

async function readEsp32S3Revision(flasher, { signal } = {}) {
  const block1 = flasher.chip.efuseBase + 0x44;
  const block2 = flasher.chip.efuseBlock2Addr;
  const r12 = await flasher.readReg(block1 + 12, { signal });
  const r20 = await flasher.readReg(block1 + 20, { signal });
  const rawMinor = (((r20 >>> 23) & 0x1) << 3) + ((r12 >>> 18) & 0x7);
  let eco0 = false;
  if ((rawMinor & 0x7) === 0) {
    const blkMajor = (await flasher.readReg(block2 + 16, { signal })) & 0x3;
    const blkMinor = (r12 >>> 24) & 0x7;
    eco0 = blkMajor === 1 && blkMinor === 1;
  }
  const major = eco0 ? 0 : (r20 >>> 24) & 0x3;
  const minor = eco0 ? 0 : rawMinor;
  return { r12, major, minor };
}

async function describeEsp32S3(flasher, { signal } = {}) {
  const { r12, major, minor } = await readEsp32S3Revision(flasher, { signal });
  const pkg = (r12 >>> 21) & 0x7;
  const names = {
    0: "ESP32-S3 (QFN56)",
    1: "ESP32-S3-PICO-1 (LGA56)"
  };
  return `${names[pkg] || "unknown ESP32-S3"} (revision v${major}.${minor})`;
}

export const CHIP_DEFINITIONS = Object.freeze([
  Object.freeze({
    chipName: "ESP32",
    imageChipId: 0,
    usesMagicValue: true,
    magicValues: Object.freeze([0x00f01d83]),
    efuseBase: 0x3ff5a000,
    macEfuseReg: 0x3ff5a004,
    apbCtrlDateReg: 0x3ff6607c,
    spiRegBase: 0x3ff42000,
    spiUsrOffset: 0x1c,
    spiUsr1Offset: 0x20,
    spiUsr2Offset: 0x24,
    spiMosiDlenOffset: 0x28,
    spiMisoDlenOffset: 0x2c,
    spiW0Offset: 0x80,
    spiAddrRegMsb: true,
    flashDeflBeginEncryptWord: false,
    usbOtgSupported: false,
    readMac: readMacFromEfuseWords,
    getChipRevision: async (flasher, options) => (await readEsp32Revision(flasher, options)).major,
    getMajorChipVersion: async (flasher, options) => (await readEsp32Revision(flasher, options)).major,
    getMinorChipVersion: async (flasher, options) => (await readEsp32Revision(flasher, options)).minor,
    getChipDescription: describeEsp32,
    stubPath: `./vendor/esp-flasher-stub-${ESP_FLASHER_STUB_VERSION}-esp32.json`,
    stubSha256: "0ea454861cdbbad67126a96a1231dd8fe86554eda528e1c1ad5740e054576d5d"
  }),
  Object.freeze({
    chipName: "ESP32-C3",
    imageChipId: 5,
    usesMagicValue: false,
    magicValues: Object.freeze([0x6921506f, 0x1b31506f, 0x4881606f, 0x4361606f]),
    efuseBase: 0x60008800,
    macEfuseReg: 0x60008844,
    spiRegBase: 0x60002000,
    spiUsrOffset: 0x18,
    spiUsr1Offset: 0x1c,
    spiUsr2Offset: 0x20,
    spiMosiDlenOffset: 0x24,
    spiMisoDlenOffset: 0x28,
    spiW0Offset: 0x58,
    spiAddrRegMsb: true,
    flashDeflBeginEncryptWord: true,
    usbOtgSupported: false,
    readMac: readMacFromEfuseWords,
    getChipRevision: async (flasher, options) => (await readEsp32C3Revision(flasher, options)).minor & 0x7,
    getMajorChipVersion: async (flasher, options) => (await readEsp32C3Revision(flasher, options)).major,
    getMinorChipVersion: async (flasher, options) => (await readEsp32C3Revision(flasher, options)).minor,
    getChipDescription: describeEsp32C3,
    stubPath: `./vendor/esp-flasher-stub-${ESP_FLASHER_STUB_VERSION}-esp32c3.json`,
    stubSha256: "f7a743c914f8c79e59f2aa5d534f34216129ef7006d710986390017ad2c3923d"
  }),
  Object.freeze({
    chipName: "ESP32-C6",
    imageChipId: 13,
    usesMagicValue: false,
    magicValues: Object.freeze([0x2ce0806f]),
    efuseBase: 0x600b0800,
    macEfuseReg: 0x600b0844,
    spiRegBase: 0x60003000,
    spiUsrOffset: 0x18,
    spiUsr1Offset: 0x1c,
    spiUsr2Offset: 0x20,
    spiMosiDlenOffset: 0x24,
    spiMisoDlenOffset: 0x28,
    spiW0Offset: 0x58,
    spiAddrRegMsb: true,
    flashDeflBeginEncryptWord: false,
    usbOtgSupported: false,
    readMac: readMacFromEfuseWords,
    getChipRevision: async (flasher, options) => {
      const { major, minor } = await readEsp32C6Revision(flasher, options);
      return major * 100 + minor;
    },
    getMajorChipVersion: async (flasher, options) => (await readEsp32C6Revision(flasher, options)).major,
    getMinorChipVersion: async (flasher, options) => (await readEsp32C6Revision(flasher, options)).minor,
    getChipDescription: describeEsp32C6,
    stubPath: `./vendor/esp-flasher-stub-${ESP_FLASHER_STUB_VERSION}-esp32c6.json`,
    stubSha256: "f377445743bd1a85a479b0901dbc7bba49441a45bc3c4c8a5ff90ababfa1cfbd"
  }),
  Object.freeze({
    chipName: "ESP32-S3",
    imageChipId: 9,
    usesMagicValue: false,
    magicValues: Object.freeze([0x00000009]),
    efuseBase: 0x60007000,
    macEfuseReg: 0x60007044,
    efuseBlock2Addr: 0x6000705c,
    spiRegBase: 0x60002000,
    spiUsrOffset: 0x18,
    spiUsr1Offset: 0x1c,
    spiUsr2Offset: 0x20,
    spiMosiDlenOffset: 0x24,
    spiMisoDlenOffset: 0x28,
    spiW0Offset: 0x58,
    spiAddrRegMsb: true,
    flashDeflBeginEncryptWord: true,
    uartDevBufNoReg: 0x3fcef14c,
    uartDevBufNoUsbOtg: 3,
    usbOtgSupported: true,
    usbRamBlock: ESP_USB_OTG_RAM_BLOCK,
    readMac: readMacFromEfuseWords,
    getMajorChipVersion: async (flasher, options) => (await readEsp32S3Revision(flasher, options)).major,
    getMinorChipVersion: async (flasher, options) => (await readEsp32S3Revision(flasher, options)).minor,
    getChipDescription: describeEsp32S3,
    stubPath: `./vendor/esp-flasher-stub-${ESP_FLASHER_STUB_VERSION}-esp32s3.json`,
    stubSha256: "02363c2674ee9d8df3d2087ae3e68a3090b6cba14fa85c7c75c78c5d11e97ede"
  })
]);

export function findChipById(chipId, chips = CHIP_DEFINITIONS) {
  return chips.find((chip) => chip.imageChipId === chipId) || null;
}

export function findChipByMagic(magic, chips = CHIP_DEFINITIONS) {
  const normalized = magic >>> 0;
  return chips.find((chip) => chip.magicValues?.includes(normalized)) || null;
}

export function isSerialPortOpen(port) {
  return Boolean(port && (port.readable != null || port.writable != null));
}

export class WebSerialTransport {
  constructor(port, {
    bufferSize = DEFAULT_SERIAL_BUFFER_SIZE,
    onTrace = null,
    onOpened = null
  } = {}) {
    this.port = port;
    this.bufferSize = bufferSize;
    this.onTrace = onTrace;
    this.onOpened = onOpened;
    this.baudRate = DEFAULT_BAUD_RATE;
    this.decoder = new SlipDecoder();
    this.reading = false;
    this.readLoopPromise = null;
    this.reader = null;
    this.readError = null;
    this.readDone = false;
    this.allowNoise = false;
    this.rxActivityCount = 0;
    this.waiters = new Set();
    this.dtr = false;
    this.rts = false;
    this.activeWrites = 0;
    this.activeWriters = new Set();
  }

  trace(message) {
    if (typeof this.onTrace === "function") this.onTrace(message);
  }

  getInfo() {
    return typeof this.port?.getInfo === "function" ? this.port.getInfo() || {} : {};
  }

  getVid() {
    return this.getInfo().usbVendorId;
  }

  getPid() {
    return this.getInfo().usbProductId;
  }

  describe() {
    const { usbVendorId, usbProductId } = this.getInfo();
    if (usbVendorId && usbProductId) {
      return `WebSerial VID 0x${usbVendorId.toString(16)} PID 0x${usbProductId.toString(16)}`;
    }
    return "WebSerial";
  }

  setNoiseAllowed(allowed) {
    this.allowNoise = Boolean(allowed);
  }

  notifyWaiters() {
    for (const notify of this.waiters) notify();
  }

  // Opens a closed port with the configured buffer size, or adopts an already-open port without
  // re-opening it (avoiding extra USB-Serial/JTAG open/close cycles).
  async connect(baudRate = DEFAULT_BAUD_RATE, {
    signal,
    bufferSize = this.bufferSize,
    allowNoise = false
  } = {}) {
    throwIfAborted(signal);
    this.baudRate = baudRate;
    this.allowNoise = Boolean(allowNoise);
    if (!isSerialPortOpen(this.port)) {
      await this.port.open({ baudRate, bufferSize });
    }
    throwIfAborted(signal);
    this.onOpened?.();
    this.decoder.reset();
    this.readError = null;
    this.readDone = false;
    if (!this.readLoopPromise && this.port?.readable) this.startReadLoop();
  }

  startReadLoop() {
    this.reading = true;
    const loop = this.runReadLoop().finally(() => {
      if (this.readLoopPromise === loop) this.readLoopPromise = null;
      this.reading = false;
      this.notifyWaiters();
    });
    this.readLoopPromise = loop;
    return loop;
  }

  async runReadLoop() {
    let emptyReads = 0;
    while (this.reading && this.port?.readable) {
      let reader = null;
      let fatal = false;
      try {
        reader = this.port.readable.getReader();
        this.reader = reader;
        while (this.reading) {
          const { value, done } = await reader.read();
          if (done) {
            this.readDone = true;
            this.trace("Serial port done");
            fatal = true;
            break;
          }
          if (value && value.length > 0) {
            emptyReads = 0;
            this.rxActivityCount++;
            const chunk = value instanceof Uint8Array ? value : Uint8Array.from(value);
            this.trace(`Read ${chunk.length} bytes: ${formatHexTrace(chunk)}`);
            try {
              this.decoder.push(chunk, { allowNoise: this.allowNoise });
            } catch (error) {
              this.readError = error;
            }
            this.notifyWaiters();
          } else {
            emptyReads++;
            if (emptyReads >= 100) {
              this.readDone = true;
              fatal = true;
              break;
            }
            await abortableDelay(1);
          }
        }
      } catch (error) {
        if (this.reading) {
          if (RECOVERABLE_SERIAL_ERRORS.has(error?.name)) {
            this.trace(`Recoverable serial error: ${error?.message || error}`);
            this.decoder.flushPartial();
          } else {
            this.readError = error;
            this.trace(`Serial read error: ${error?.message || error}`);
            fatal = true;
          }
        }
      } finally {
        if (reader) {
          try { reader.releaseLock(); } catch (_error) {}
          if (this.reader === reader) this.reader = null;
        }
        this.notifyWaiters();
      }
      if (fatal || !this.reading || !this.port?.readable) break;
    }
  }

  async setSignals({ dataTerminalReady, requestToSend }, { signal } = {}) {
    throwIfAborted(signal);
    if (typeof this.port?.setSignals !== "function") {
      throw namedError("NotSupportedError", "This serial adapter cannot toggle DTR/RTS signals.");
    }
    const nextDtr = dataTerminalReady === undefined ? this.dtr : Boolean(dataTerminalReady);
    const nextRts = requestToSend === undefined ? this.rts : Boolean(requestToSend);
    await this.port.setSignals({ dataTerminalReady: nextDtr, requestToSend: nextRts });
    this.dtr = nextDtr;
    this.rts = nextRts;
  }

  setDTR(value, options) {
    return this.setSignals({ dataTerminalReady: Boolean(value) }, options);
  }

  setRTS(value, options) {
    return this.setSignals({ requestToSend: Boolean(value) }, options);
  }

  async writeRaw(bytes, { signal } = {}) {
    throwIfAborted(signal);
    if (!this.port?.writable) throw namedError("NetworkError", "Serial output stream is unavailable.");
    const writer = this.port.writable.getWriter();
    this.activeWrites++;
    this.activeWriters.add(writer);
    let handedOff = false;
    const finishWrite = () => {
      this.activeWriters.delete(writer);
      try { writer.releaseLock(); } catch (_error) {}
      this.activeWrites--;
    };
    try {
      throwIfAborted(signal);
      this.trace(`Write ${bytes.length} bytes: ${formatHexTrace(bytes)}`);
      throwIfAborted(signal);
      let writePromise;
      try {
        writePromise = Promise.resolve(writer.write(bytes));
      } catch (error) {
        writePromise = Promise.reject(error);
      }
      if (!signal) {
        await writePromise;
        return;
      }
      await new Promise((resolve, reject) => {
        const onAbort = () => {
          handedOff = true;
          writePromise.then(finishWrite, finishWrite);
          reject(abortError(signal));
        };
        if (signal.aborted) {
          onAbort();
          return;
        }
        signal.addEventListener("abort", onAbort, { once: true });
        writePromise.then(
          () => { signal.removeEventListener("abort", onAbort); resolve(); },
          (error) => { signal.removeEventListener("abort", onAbort); reject(error); }
        );
      });
    } finally {
      if (!handedOff) finishWrite();
    }
  }

  writePacket(payload, options) {
    return this.writeRaw(slipEncode(payload), options);
  }

  flushInput() {
    this.decoder.flushFrames();
    this.readError = null;
  }

  getBannerText() {
    return this.decoder.getBannerText();
  }

  clearBanner() {
    this.decoder.clearBanner();
  }

  async readPacket({ timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const deadline = Date.now() + timeoutMs;
    while (true) {
      throwIfAborted(signal);
      const frame = this.decoder.shiftFrame();
      if (frame) return frame;
      if (this.readError) {
        const error = this.readError;
        this.readError = null;
        throw error;
      }
      if (this.readDone || (!this.reading && !this.readLoopPromise)) {
        throw namedError("SerialReadError", "Serial data stream stopped.");
      }
      const remaining = deadline - Date.now();
      if (remaining <= 0) {
        throw namedError("SerialTimeoutError", `Timed out waiting for serial packet after ${timeoutMs} ms.`);
      }
      await new Promise((resolve, reject) => {
        let settled = false;
        const done = (fn, arg) => {
          if (settled) return;
          settled = true;
          clearTimeout(timer);
          this.waiters.delete(onNotify);
          signal?.removeEventListener("abort", onAbort);
          fn(arg);
        };
        const onNotify = () => done(resolve);
        const onAbort = () => done(reject, abortError(signal));
        const timer = setTimeout(() => done(resolve), remaining);
        this.waiters.add(onNotify);
        signal?.addEventListener("abort", onAbort, { once: true });
      });
    }
  }

  async drainInput({ idleMs = 100, maxMs = 400, signal } = {}) {
    const overallDeadline = Date.now() + maxMs;
    while (Date.now() < overallDeadline) {
      throwIfAborted(signal);
      const activityBefore = this.rxActivityCount;
      const waitMs = Math.min(idleMs, overallDeadline - Date.now());
      await new Promise((resolve, reject) => {
        let settled = false;
        const done = (fn, arg) => {
          if (settled) return;
          settled = true;
          clearTimeout(timer);
          this.waiters.delete(onNotify);
          signal?.removeEventListener("abort", onAbort);
          fn(arg);
        };
        const onNotify = () => done(resolve);
        const onAbort = () => done(reject, abortError(signal));
        const timer = setTimeout(() => done(resolve), waitMs);
        this.waiters.add(onNotify);
        signal?.addEventListener("abort", onAbort, { once: true });
      });
      if (this.rxActivityCount === activityBefore) break;
    }
    this.flushInput();
  }

  // Stops the read loop and waits until both streams are unlocked, leaving the port open for a
  // zero-close handover to the live serial monitor. When disconnecting, stuck writes are aborted
  // so port.close() does not fail on a permanently locked writable stream.
  async release({ timeoutMs = DEFAULT_RELEASE_TIMEOUT_MS, abortWrites = false } = {}) {
    const deadline = Date.now() + timeoutMs;
    this.reading = false;
    this.allowNoise = false;
    this.notifyWaiters();
    const activeReader = this.reader;
    const awaitWithDeadline = async (promise) => {
      const remaining = deadline - Date.now();
      if (remaining <= 0) throw namedError("SerialCleanupError", "The flasher did not release the serial port.");
      const safe = Promise.resolve(promise);
      safe.catch(() => {});
      let timer;
      try {
        await Promise.race([
          safe,
          new Promise((_, reject) => {
            timer = setTimeout(
              () => reject(namedError("SerialCleanupError", "The flasher did not release the serial port.")),
              remaining
            );
          })
        ]);
      } finally {
        clearTimeout(timer);
      }
    };
    let cancelError = null;
    if (this.port?.readable?.locked && activeReader && this.reader === activeReader) {
      try {
        await awaitWithDeadline(activeReader.cancel());
      } catch (error) {
        if (this.reader === activeReader || error?.name === "SerialCleanupError") {
          cancelError ||= error;
        }
      }
    }
    if (this.readLoopPromise) {
      try {
        await awaitWithDeadline(this.readLoopPromise);
      } catch (error) {
        cancelError ||= error;
      }
    }
    if (abortWrites && this.activeWriters.size > 0) {
      for (const writer of Array.from(this.activeWriters)) {
        if (typeof writer.abort === "function") {
          try {
            await awaitWithDeadline(
              writer.abort(namedError("AbortError", "Serial transport disconnected."))
            );
          } catch (error) {
            if (error?.name === "SerialCleanupError") cancelError ||= error;
          }
        }
      }
    }
    while (this.activeWrites > 0 || this.port?.readable?.locked || this.port?.writable?.locked) {
      if (Date.now() >= deadline) {
        throw namedError("SerialCleanupError", "The flasher did not release the serial port.");
      }
      await abortableDelay(10);
    }
    this.reader = null;
    if (cancelError) throw cancelError;
  }

  async disconnect({ timeoutMs = DEFAULT_RELEASE_TIMEOUT_MS } = {}) {
    let error = null;
    try {
      await this.release({ timeoutMs, abortWrites: true });
    } catch (failure) {
      error = failure;
    }
    if (isSerialPortOpen(this.port) && typeof this.port.close === "function") {
      try {
        await this.port.close();
      } catch (failure) {
        error ||= failure;
      }
    }
    if (isSerialPortOpen(this.port)) {
      error ||= namedError("SerialCleanupError", "Native serial-port closure could not be confirmed.");
    }
    if (error) throw error;
  }
}

// Native USB-Serial/JTAG download-mode reset sequence for ESP32-C3/C6/S3 (VID 0x303a PID 0x1001).
// Keeps the exact (0,0) -> (1,0) -> (1,1) -> (0,1) -> (0,0) edge sequence required by the chip's
// auto-download state machine.
export async function usbJtagSerialReset(transport, { signal, delay = abortableDelay } = {}) {
  let rtsAsserted = false;
  try {
    await transport.setSignals({ dataTerminalReady: false, requestToSend: false }, { signal });
    await delay(100, signal);
    await transport.setSignals({ dataTerminalReady: true, requestToSend: false }, { signal });
    await delay(100, signal);
    await transport.setSignals({ dataTerminalReady: true, requestToSend: true }, { signal });
    rtsAsserted = true;
    await transport.setSignals({ dataTerminalReady: false, requestToSend: true }, { signal });
    await delay(100, signal);
    await transport.setSignals({ dataTerminalReady: false, requestToSend: false }, { signal });
    rtsAsserted = false;
  } finally {
    if (rtsAsserted) {
      try { await transport.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_error) {}
    }
  }
}

// Classic DTR/RTS transistor auto-reset sequence for USB-UART bridges (CP2102, CH340, FTDI).
export async function classicReset(transport, resetDelayMs = 50, { signal, delay = abortableDelay } = {}) {
  let rtsAsserted = false;
  try {
    await transport.setSignals({ dataTerminalReady: false, requestToSend: true }, { signal });
    rtsAsserted = true;
    await delay(100, signal);
    await transport.setSignals({ dataTerminalReady: true, requestToSend: false }, { signal });
    rtsAsserted = false;
    await delay(resetDelayMs, signal);
    await transport.setSignals({ dataTerminalReady: false, requestToSend: false }, { signal });
  } finally {
    if (rtsAsserted) {
      try { await transport.setSignals({ dataTerminalReady: false, requestToSend: false }); } catch (_error) {}
    }
  }
}

// Hardware EN reset pulse into user firmware. Always releases EN best-effort if aborted after
// asserting RTS so the chip is never stranded in reset.
export async function hardReset(transport, { signal, delay = abortableDelay, usingUsbOtg = false } = {}) {
  await transport.setSignals({ dataTerminalReady: false, requestToSend: true }, { signal });
  try {
    await delay(usingUsbOtg ? 200 : 100, signal);
  } finally {
    try {
      await transport.setSignals({ dataTerminalReady: false, requestToSend: false });
    } catch (_error) {}
  }
  if (usingUsbOtg) await delay(200, signal);
}

// Compresses bytes into a standard RFC 1950 zlib stream using browser-native CompressionStream.
// Reads and writes concurrently so large firmware images never deadlock the transform queue.
export async function deflateZlib(bytes, { signal } = {}) {
  throwIfAborted(signal);
  if (typeof CompressionStream !== "function") {
    throw namedError("NotSupportedError", "This browser lacks CompressionStream support.");
  }
  const stream = new CompressionStream("deflate");
  const writer = stream.writable.getWriter();
  const reader = stream.readable.getReader();
  const chunks = [];
  const abortStream = () => {
    const reason = abortError(signal);
    writer.abort(reason).catch(() => {});
    reader.cancel(reason).catch(() => {});
  };
  signal?.addEventListener("abort", abortStream, { once: true });
  try {
    const writing = (async () => {
      for (let offset = 0; offset < bytes.length; offset += COMPRESSION_CHUNK_BYTES) {
        throwIfAborted(signal);
        await writer.write(bytes.subarray(offset, Math.min(bytes.length, offset + COMPRESSION_CHUNK_BYTES)));
      }
      await writer.close();
    })();
    const reading = (async () => {
      while (true) {
        throwIfAborted(signal);
        const { value, done } = await reader.read();
        if (done) break;
        if (value && value.length > 0) chunks.push(value);
      }
    })();
    await Promise.all([writing, reading]);
    throwIfAborted(signal);
    return concatBytes(chunks);
  } finally {
    signal?.removeEventListener("abort", abortStream);
    try { writer.releaseLock(); } catch (_error) {}
    try { reader.releaseLock(); } catch (_error) {}
  }
}

// Measures how many uncompressed bytes each compressed flash block expands to using browser-native
// DecompressionStream, verifying that the stream inflates back to expectedTotal before erasing.
export async function measureDeflatedBlockSizes(compressed, blockSize, expectedTotal, { signal } = {}) {
  const numBlocks = Math.ceil(compressed.length / blockSize);
  const sizes = new Array(numBlocks).fill(0);
  if (numBlocks === 0) return sizes;
  if (typeof DecompressionStream !== "function") {
    sizes.fill(expectedTotal);
    return sizes;
  }
  throwIfAborted(signal);
  const stream = new DecompressionStream("deflate");
  const writer = stream.writable.getWriter();
  const reader = stream.readable.getReader();
  let inflated = 0;
  const abortStream = () => {
    const reason = abortError(signal);
    writer.abort(reason).catch(() => {});
    reader.cancel(reason).catch(() => {});
  };
  signal?.addEventListener("abort", abortStream, { once: true });
  const reading = (async () => {
    while (true) {
      throwIfAborted(signal);
      const { value, done } = await reader.read();
      if (done) break;
      if (value) inflated += value.byteLength;
    }
  })();
  reading.catch(() => {});
  try {
    for (let seq = 0; seq < numBlocks; seq++) {
      throwIfAborted(signal);
      const before = inflated;
      const start = seq * blockSize;
      const end = Math.min(compressed.length, start + blockSize);
      await writer.write(compressed.subarray(start, end));
      let observed;
      do {
        observed = inflated;
        await Promise.resolve();
      } while (inflated !== observed);
      sizes[seq] = inflated - before;
    }
    const beforeClose = inflated;
    await writer.close();
    await reading;
    throwIfAborted(signal);
    sizes[numBlocks - 1] += inflated - beforeClose;
    if (inflated !== expectedTotal) {
      throw namedError(
        "CompressionError",
        `Compressed stream inflated to ${inflated} bytes, expected ${expectedTotal} bytes.`
      );
    }
    return sizes;
  } catch (error) {
    writer.abort(error).catch(() => {});
    reader.cancel(error).catch(() => {});
    await reading.catch(() => {});
    throw error;
  } finally {
    signal?.removeEventListener("abort", abortStream);
    try { writer.releaseLock(); } catch (_error) {}
    try { reader.releaseLock(); } catch (_error) {}
  }
}

// Computes conservative per-block uncompressed erase/write budgets from DecompressionStream
// measurements. Propagates delayed emissions back across preceding zero-output blocks (for
// runtimes whose DecompressionStream buffers 64 KiB+ before flushing) and widens by +/-2 blocks.
export function computeBlockInflatedBudgets(blockInflatedSizes, compressedLength, paddedLength, blockSize) {
  const numBlocks = blockInflatedSizes.length;
  const propagated = blockInflatedSizes.slice();
  let lastEmission = 0;
  for (let seq = 0; seq < numBlocks; seq++) {
    if (propagated[seq] > 0) {
      const emitted = propagated[seq];
      for (let j = lastEmission; j < seq; j++) {
        if (emitted > propagated[j]) propagated[j] = emitted;
      }
      lastEmission = seq;
    }
  }
  const budgets = new Array(numBlocks);
  for (let seq = 0; seq < numBlocks; seq++) {
    const chunkLen = Math.min(blockSize, Math.max(0, compressedLength - seq * blockSize));
    let budget = compressedLength > 0 ? Math.ceil((chunkLen / compressedLength) * paddedLength) : paddedLength;
    for (let n = Math.max(0, seq - 2); n <= Math.min(numBlocks - 1, seq + 2); n++) {
      if (propagated[n] > budget) budget = propagated[n];
    }
    budgets[seq] = budget;
  }
  return budgets;
}

export class EspSerialFlasher {
  constructor({
    transport,
    baudRate = DEFAULT_BAUD_RATE,
    onLog = () => {},
    loadStub = null,
    fetchImpl = globalThis.fetch,
    cryptoImpl = globalThis.crypto,
    delay = abortableDelay,
    chips = CHIP_DEFINITIONS
  }) {
    if (!transport) throw new TypeError("EspSerialFlasher requires a transport.");
    this.transport = transport;
    this.baudRate = baudRate;
    this.onLog = onLog;
    this.loadStub = loadStub;
    this.fetchImpl = fetchImpl;
    this.cryptoImpl = cryptoImpl;
    this.delay = delay;
    this.chips = chips;
    this.chip = null;
    this.isStub = false;
    this.syncStubDetected = false;
    this.secureDownloadMode = false;
    this.securityInfoCache = null;
    this.usingUsbOtg = null;
    this.flashWriteSize = ESP_FLASH_WRITE_SIZE;
    this.ramBlockSize = ESP_ROM_RAM_BLOCK;
  }

  log(message, newline = true) {
    this.onLog(newline ? `${message}\n` : message);
  }

  isUsbJtagSerialPort() {
    return this.transport.getVid() === USB_VID_ESPRESSIF && this.transport.getPid() === USB_PID_JTAG_SERIAL;
  }

  async usesUsbOtg({ signal } = {}) {
    if (this.usingUsbOtg !== null) return this.usingUsbOtg;
    if (!this.chip?.usbOtgSupported) {
      this.usingUsbOtg = false;
      return false;
    }
    const vid = this.transport.getVid();
    const pid = this.transport.getPid();
    if (vid === USB_VID_ESPRESSIF && pid === this.chip.imageChipId) {
      this.usingUsbOtg = true;
      return true;
    }
    if (vid === USB_VID_ESPRESSIF && pid === USB_PID_JTAG_SERIAL) {
      this.usingUsbOtg = false;
      return false;
    }
    if (this.secureDownloadMode || this.transport.readDone) {
      this.usingUsbOtg = false;
      return false;
    }
    if ((vid === undefined || vid === USB_VID_ESPRESSIF) && this.chip.uartDevBufNoReg !== undefined) {
      const reg = await this.readReg(this.chip.uartDevBufNoReg, { signal });
      this.usingUsbOtg = (reg & 0xff) === this.chip.uartDevBufNoUsbOtg;
      return this.usingUsbOtg;
    }
    this.usingUsbOtg = false;
    return false;
  }

  async readCommandResponse(expectedOp, { timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const deadline = Date.now() + timeoutMs;
    for (let attempt = 0; attempt < 100; attempt++) {
      const remaining = deadline - Date.now();
      if (remaining <= 0) {
        throw namedError(
          "SerialTimeoutError",
          `Timed out waiting for serial packet after ${timeoutMs} ms.`
        );
      }
      const frame = await this.transport.readPacket({ timeoutMs: remaining, signal });
      if (frame.length < 8) continue;
      if (frame[0] !== 1) continue;
      const op = frame[1];
      const value = readU32le(frame, 4);
      const data = frame.subarray(8);
      if (expectedOp === null || op === expectedOp) return { value, data };
      if (data.length >= 2 && data[0] !== 0 && data[1] === ROM_INVALID_RECV_MSG) {
        await this.transport.drainInput({ signal });
        throw namedError("RomInvalidCommandError", `ROM rejected command 0x${op.toString(16)}.`);
      }
    }
    throw namedError("SerialProtocolError", "Invalid response while waiting for command reply.");
  }

  async command(op, data = new Uint8Array(0), {
    chk = 0,
    timeoutMs = DEFAULT_TIMEOUT_MS,
    signal
  } = {}) {
    throwIfAborted(signal);
    this.transport.flushInput();
    this.transport.trace(
      `command op:0x${op.toString(16).padStart(2, "0")} len=${data.length} timeout=${timeoutMs}ms`
    );
    const packet = new Uint8Array(8 + data.length);
    packet[0] = 0x00;
    packet[1] = op;
    const len = u16le(data.length);
    packet[2] = len[0];
    packet[3] = len[1];
    packet.set(u32le(chk), 4);
    packet.set(data, 8);
    await this.transport.writePacket(packet, { signal });
    return this.readCommandResponse(op, { timeoutMs, signal });
  }

  async checkCommand(description, op, data = new Uint8Array(0), {
    chk = 0,
    respLen = 0,
    timeoutMs = DEFAULT_TIMEOUT_MS,
    signal
  } = {}) {
    const response = await this.command(op, data, { chk, timeoutMs, signal });
    if (response.data.length < respLen + 2) {
      if ((response.data.length === 2 || response.data.length === 4) && response.data[0] !== 0) {
        const error = namedError(
          "CommandStatusError",
          `Failed to ${description} (status 0x${response.data[0].toString(16)}, code 0x${response.data[1].toString(16)}).`
        );
        error.status = response.data[0];
        error.code = response.data[1];
        throw error;
      }
      throw namedError(
        "CommandStatusError",
        `Failed to ${description}: expected ${respLen + 2} bytes, got ${response.data.length}.`
      );
    }
    const status = response.data[respLen];
    const errorCode = response.data[respLen + 1];
    if (status !== 0) {
      const error = namedError(
        "CommandStatusError",
        `Failed to ${description} (status 0x${status.toString(16)}, code 0x${errorCode.toString(16)}).`
      );
      error.status = status;
      error.code = errorCode;
      throw error;
    }
    return respLen > 0 ? response.data.subarray(0, respLen) : response.value;
  }

  async readReg(address, { timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const payload = new Uint8Array(u32le(address));
    const value = await this.checkCommand(`read register 0x${address.toString(16)}`, ESP_READ_REG, payload, {
      timeoutMs,
      signal
    });
    return value >>> 0;
  }

  async writeReg(address, value, { mask = 0xffffffff, delayUs = 0, timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const payload = new Uint8Array([
      ...u32le(address),
      ...u32le(value),
      ...u32le(mask),
      ...u32le(delayUs)
    ]);
    await this.checkCommand(`write register 0x${address.toString(16)}`, ESP_WRITE_REG, payload, {
      timeoutMs,
      signal
    });
  }

  async sync({ signal } = {}) {
    const payload = new Uint8Array(36);
    payload[0] = 0x07;
    payload[1] = 0x07;
    payload[2] = 0x12;
    payload[3] = 0x20;
    payload.fill(0x55, 4);
    const first = await this.command(ESP_SYNC, payload, { timeoutMs: SYNC_TIMEOUT_MS, signal });
    let allZero = first.value === 0;
    for (let i = 0; i < 7; i++) {
      const reply = await this.readCommandResponse(ESP_SYNC, { timeoutMs: SYNC_TIMEOUT_MS, signal });
      allZero = allZero && reply.value === 0;
    }
    this.syncStubDetected = allZero;
    return first;
  }

  buildResetSteps(resetMode) {
    if (resetMode === "no_reset") return [];
    if (resetMode === "usb_reset" || this.isUsbJtagSerialPort()) {
      return [(signal) => usbJtagSerialReset(this.transport, { signal, delay: this.delay })];
    }
    return [
      (signal) => classicReset(this.transport, 50, { signal, delay: this.delay }),
      (signal) => classicReset(this.transport, 550, { signal, delay: this.delay })
    ];
  }

  async connectAttempt(resetStep, { signal } = {}) {
    this.transport.clearBanner();
    this.transport.setNoiseAllowed(true);
    try {
      if (resetStep) await resetStep(signal);
      let lastError = "No sync reply received.";
      for (let i = 0; i < 5; i++) {
        throwIfAborted(signal);
        this.transport.flushInput();
        try {
          await this.sync({ signal });
          this.transport.clearBanner();
          return { ok: true };
        } catch (error) {
          if (signal?.aborted) throw error;
          lastError = error?.message || String(error);
        }
      }
      const banner = this.transport.getBannerText();
      const bootMatch = banner.match(/boot:(0x[0-9a-fA-F]+)([\s\S]*?waiting for download)?/);
      if (bootMatch) {
        if (bootMatch[2]) {
          lastError = "Download mode detected, but no sync reply was received.";
        } else {
          lastError = `Wrong boot mode detected (${bootMatch[1]}). Put the chip into download mode.`;
        }
      }
      return { ok: false, error: lastError };
    } finally {
      this.transport.setNoiseAllowed(false);
    }
  }

  async getSecurityInfo({ useCache = true, signal } = {}) {
    if (useCache && this.securityInfoCache) return this.securityInfoCache;
    let raw;
    let short = false;
    try {
      raw = await this.checkCommand("get security info", ESP_GET_SECURITY_INFO, new Uint8Array(0), {
        respLen: 20,
        signal
      });
    } catch (error) {
      if (
        signal?.aborted ||
        error?.name === "RomInvalidCommandError" ||
        error?.code === ROM_INVALID_RECV_MSG ||
        error?.code === 0xff
      ) {
        throw error;
      }
      raw = await this.checkCommand("get security info", ESP_GET_SECURITY_INFO, new Uint8Array(0), {
        respLen: 12,
        signal
      });
      short = true;
    }
    const flags = readU32le(raw, 0);
    const info = {
      flags,
      flashCryptCnt: raw[4],
      keyPurposes: Array.from(raw.subarray(5, 12)),
      chipId: short ? null : readU32le(raw, 12),
      apiVersion: short ? null : readU32le(raw, 16),
      secureDownloadEnable: Boolean(flags & SECURITY_FLAG_SECURE_DOWNLOAD)
    };
    this.securityInfoCache = info;
    return info;
  }

  async identifyChip({ signal } = {}) {
    try {
      const info = await this.getSecurityInfo({ useCache: false, signal });
      if (info.chipId !== null) {
        const chip = findChipById(info.chipId, this.chips);
        if (!chip) throw namedError("UnsupportedChipError", `Unsupported chip ID: 0x${info.chipId.toString(16)}.`);
        this.secureDownloadMode = info.secureDownloadEnable;
        return chip;
      }
    } catch (error) {
      if (signal?.aborted || error?.name === "UnsupportedChipError") throw error;
      this.transport.trace(`GET_SECURITY_INFO unavailable (${error?.message || error}); trying magic register.`);
    }
    const magic = await this.readReg(CHIP_DETECT_MAGIC_REG_ADDR, { signal });
    const chip = findChipByMagic(magic, this.chips);
    if (!chip) {
      throw namedError("UnsupportedChipError", `Unsupported chip magic value: 0x${magic.toString(16)}.`);
    }
    return chip;
  }

  async readMac({ signal } = {}) {
    if (!this.chip) throw namedError("ChipDetectionError", "Chip must be detected before reading MAC.");
    return this.chip.readMac(this, { signal });
  }

  async memBegin(size, numBlocks, blockSize, offset, { signal } = {}) {
    const payload = new Uint8Array([
      ...u32le(size),
      ...u32le(numBlocks),
      ...u32le(blockSize),
      ...u32le(offset)
    ]);
    await this.checkCommand("enter RAM download mode", ESP_MEM_BEGIN, payload, { signal });
  }

  async memBlock(block, seq, { signal } = {}) {
    const payload = new Uint8Array(16 + block.length);
    payload.set(u32le(block.length), 0);
    payload.set(u32le(seq), 4);
    payload.set(block, 16);
    await this.checkCommand("write to target RAM", ESP_MEM_DATA, payload, {
      chk: checksum(block),
      signal
    });
  }

  async memFinish(entry, { signal } = {}) {
    const payload = new Uint8Array([
      ...u32le(entry === 0 ? 1 : 0),
      ...u32le(entry)
    ]);
    await this.checkCommand("leave RAM download mode", ESP_MEM_END, payload, {
      timeoutMs: 200,
      signal
    });
  }

  async runStub({ signal } = {}) {
    if (this.syncStubDetected) {
      this.log("Stub is already running. No upload is necessary.");
      this.isStub = true;
      return this.chip;
    }
    if (this.secureDownloadMode) {
      this.log("Stub flasher is disabled in Secure Download Mode.");
      this.isStub = false;
      return this.chip;
    }
    const rawStub = this.loadStub
      ? await this.loadStub(this.chip.chipName, this.chip, { signal })
      : await fetchStubPayload(this.chip, {
        fetchImpl: this.fetchImpl,
        cryptoImpl: this.cryptoImpl,
        signal
      });
    const stub = validateStubPayload(rawStub, this.chip.chipName);
    const isUsbOtg = await this.usesUsbOtg({ signal });
    this.ramBlockSize = isUsbOtg ? this.chip.usbRamBlock : ESP_ROM_RAM_BLOCK;
    this.log("Uploading stub...");
    const segments = [
      { bytes: decodeBase64(stub.text), offset: stub.text_start },
      { bytes: decodeBase64(stub.data), offset: stub.data_start }
    ];
    for (const segment of segments) {
      if (!segment.bytes.length) continue;
      const numBlocks = Math.ceil(segment.bytes.length / this.ramBlockSize);
      await this.memBegin(segment.bytes.length, numBlocks, this.ramBlockSize, segment.offset, { signal });
      for (let seq = 0; seq < numBlocks; seq++) {
        const start = seq * this.ramBlockSize;
        const end = Math.min(segment.bytes.length, start + this.ramBlockSize);
        await this.memBlock(segment.bytes.subarray(start, end), seq, { signal });
      }
    }
    this.log("Running stub...");
    await this.memFinish(stub.entry, { signal });
    const greeting = await this.transport.readPacket({ timeoutMs: DEFAULT_TIMEOUT_MS, signal });
    const greetingText = String.fromCharCode(...greeting);
    if (greetingText !== "OHAI") {
      throw namedError("StubLoadError", `Failed to start stub. Unexpected response: ${greetingText}`);
    }
    this.log("Stub running...");
    this.isStub = true;
    return this.chip;
  }

  async connect({ resetMode = "default_reset", attempts = 7, signal } = {}) {
    this.securityInfoCache = null;
    this.secureDownloadMode = false;
    this.syncStubDetected = false;
    this.isStub = false;
    this.usingUsbOtg = null;
    await this.transport.connect(this.baudRate, { signal, allowNoise: true });
    this.log("Connecting...");
    const steps = this.buildResetSteps(resetMode);
    let lastError = "Failed to connect with the device.";
    let synced = false;
    try {
      for (let i = 0; i < attempts; i++) {
        throwIfAborted(signal);
        const step = steps.length > 0 ? steps[i % steps.length] : null;
        const attempt = await this.connectAttempt(step, { signal });
        if (attempt.ok) {
          synced = true;
          break;
        }
        lastError = attempt.error;
      }
    } finally {
      this.transport.setNoiseAllowed(false);
    }
    if (!synced) throw namedError("SerialConnectError", lastError);
    this.log("Detecting chip type...");
    this.chip = await this.identifyChip({ signal });
    this.log(`Chip is ${this.chip.chipName}`);
    let mac = "";
    if (!this.secureDownloadMode) {
      mac = await this.readMac({ signal });
      this.log(`MAC: ${mac}`);
    }
    await this.runStub({ signal });
    this.flashWriteSize = (await this.usesUsbOtg({ signal })) ? this.chip.usbRamBlock : ESP_FLASH_WRITE_SIZE;
    let flashId = 0;
    if (!this.secureDownloadMode) {
      flashId = await this.readFlashId({ signal });
      this.log(`Flash ID: ${flashId.toString(16)}`);
      if (flashId === 0 || flashId === 0xffffff) {
        this.log("WARNING: Failed to communicate with the flash chip.");
      }
    }
    return {
      chipName: this.chip.chipName,
      chip: this.chip,
      mac,
      flashId,
      isStub: this.isStub,
      secureDownloadMode: this.secureDownloadMode
    };
  }

  async readFlashId({ signal } = {}) {
    if (!this.chip) throw namedError("ChipDetectionError", "Chip must be detected before reading flash ID.");
    const base = this.chip.spiRegBase;
    const cmdReg = base + SPI_CMD_OFFSET;
    const addrReg = base + SPI_ADDR_OFFSET;
    const usrReg = base + this.chip.spiUsrOffset;
    const usr2Reg = base + this.chip.spiUsr2Offset;
    const misoDlenReg = base + this.chip.spiMisoDlenOffset;
    const w0Reg = base + this.chip.spiW0Offset;

    const oldUsr = await this.readReg(usrReg, { signal });
    const oldUsr2 = await this.readReg(usr2Reg, { signal });
    let succeeded = false;
    try {
      await this.writeReg(misoDlenReg, 23, { signal });
      await this.writeReg(usrReg, (SPI_USR_COMMAND | SPI_USR_MISO) >>> 0, { signal });
      await this.writeReg(usr2Reg, ((7 << 28) | SPI_FLASH_RDID) >>> 0, { signal });
      await this.writeReg(w0Reg, 0, { signal });
      await this.writeReg(addrReg, 0, { signal });
      await this.writeReg(cmdReg, SPI_CMD_USR, { signal });
      let done = false;
      for (let i = 0; i < 10; i++) {
        const status = await this.readReg(cmdReg, { signal });
        if ((status & SPI_CMD_USR) === 0) {
          done = true;
          break;
        }
      }
      if (!done) throw namedError("SpiFlashError", "SPI flash ID command did not complete in time.");
      const id = (await this.readReg(w0Reg, { signal })) & 0xffffff;
      succeeded = true;
      return id;
    } finally {
      if (!signal?.aborted && !this.transport.readDone) {
        try {
          await this.writeReg(usrReg, oldUsr, { signal });
          await this.writeReg(usr2Reg, oldUsr2, { signal });
        } catch (restoreError) {
          if (succeeded) throw restoreError;
        }
      }
    }
  }

  async detectFlashSize({ flashId, signal } = {}) {
    const id = flashId === undefined ? await this.readFlashId({ signal }) : flashId;
    const sizeCode = (id >>> 16) & 0xff;
    const detected = DETECTED_FLASH_SIZES[sizeCode];
    if (detected) this.log(`Auto-detected flash size: ${detected}`);
    return detected;
  }

  async readFlash(offset, length, {
    blockSize = 0x1000,
    maxInFlight = this.isUsbJtagSerialPort() ? 1 : 4,
    timeoutMs = FLASH_READ_TIMEOUT_MS,
    signal,
    onProgress = null
  } = {}) {
    if (!this.isStub) throw namedError("StubRequiredError", "readFlash requires the flasher stub.");
    if (!isUint32(offset)) throw new TypeError("readFlash offset must be an unsigned 32-bit integer.");
    if (!isUint32(length)) throw new TypeError("readFlash length must be an unsigned 32-bit integer.");
    if (offset + length > 0x100000000) {
      throw new RangeError("readFlash range exceeds 32-bit flash address space.");
    }
    if (!isUint32(blockSize) || blockSize <= 0) {
      throw new TypeError("readFlash blockSize must be a positive 32-bit integer.");
    }
    if (!isUint32(maxInFlight) || maxInFlight <= 0) {
      throw new TypeError("readFlash maxInFlight must be a positive 32-bit integer.");
    }
    if (length === 0) return new Uint8Array(0);
    const payload = new Uint8Array([
      ...u32le(offset),
      ...u32le(length),
      ...u32le(blockSize),
      ...u32le(maxInFlight)
    ]);
    const deadline = Date.now() + timeoutMs;
    const remainingTimeout = () => {
      const remaining = deadline - Date.now();
      if (remaining <= 0) {
        throw namedError("SerialTimeoutError", `Timed out reading flash after ${timeoutMs} ms.`);
      }
      return remaining;
    };
    const statusValue = await this.checkCommand("read flash", ESP_READ_FLASH, payload, {
      timeoutMs: Math.min(remainingTimeout(), DEFAULT_TIMEOUT_MS),
      signal
    });
    if (statusValue !== 0) {
      throw namedError("FlashReadError", `Failed to read flash: 0x${statusValue.toString(16)}.`);
    }
    let receivedDigest = false;
    try {
      const chunks = [];
      let received = 0;
      while (received < length) {
        const chunk = await this.transport.readPacket({ timeoutMs: remainingTimeout(), signal });
        if (chunk.length === 0) continue;
        if (chunk.length > blockSize || received + chunk.length > length) {
          throw namedError("FlashReadError", "Received more flash data than requested.");
        }
        if (chunk.length < blockSize && received + chunk.length < length) {
          throw namedError(
            "FlashReadError",
            `Corrupt flash read: expected 0x${blockSize.toString(16)} bytes, received 0x${chunk.length.toString(16)} bytes.`
          );
        }
        chunks.push(chunk);
        received += chunk.length;
        await this.transport.writePacket(new Uint8Array(u32le(received)), { signal });
        onProgress?.(chunk, received, length);
      }
      const digest = await this.transport.readPacket({ timeoutMs: remainingTimeout(), signal });
      receivedDigest = true;
      if (digest.length !== 16) {
        throw namedError("FlashReadError", `Expected 16-byte readFlash digest, got ${digest.length} bytes.`);
      }
      const output = concatBytes(chunks);
      const actual = md5Bytes(output);
      for (let i = 0; i < 16; i++) {
        if (digest[i] !== actual[i]) {
          throw namedError(
            "FlashVerificationError",
            `Digest mismatch: expected ${bytesToHex(digest)}, got ${bytesToHex(actual)}.`
          );
        }
      }
      return output;
    } catch (error) {
      if (!receivedDigest && !signal?.aborted && !this.transport.readDone) {
        await this.transport.drainInput({
          idleMs: READ_ERROR_DRAIN_IDLE_MS,
          maxMs: READ_ERROR_DRAIN_MAX_MS,
          signal
        }).catch(() => {});
      }
      throw error;
    }
  }

  async eraseFlash({ timeoutMs = CHIP_ERASE_TIMEOUT_MS, signal } = {}) {
    if (!this.isStub) throw namedError("StubRequiredError", "eraseFlash requires the flasher stub.");
    this.log("Erasing flash...");
    await this.checkCommand("erase flash", ESP_ERASE_FLASH, new Uint8Array(0), { timeoutMs, signal });
    this.log("Flash erase completed.");
  }

  async flashMd5sum(address, size, { signal } = {}) {
    const payload = new Uint8Array([
      ...u32le(address),
      ...u32le(size),
      ...u32le(0),
      ...u32le(0)
    ]);
    const respLen = this.isStub ? 16 : 32;
    const digest = await this.checkCommand("calculate flash md5sum", ESP_SPI_FLASH_MD5, payload, {
      respLen,
      timeoutMs: timeoutPerMb(MD5_TIMEOUT_PER_MB_MS, size),
      signal
    });
    if (digest.length === 16) return bytesToHex(digest);
    if (digest.length === 32) return String.fromCharCode(...digest).toLowerCase();
    throw namedError("FlashVerificationError", `Unexpected MD5 response length: ${digest.length}.`);
  }

  async flashDeflBegin(uncompressedSize, compressedSize, address, { signal } = {}) {
    const numBlocks = Math.ceil(compressedSize / this.flashWriteSize);
    const eraseSize = this.isStub
      ? uncompressedSize
      : Math.ceil(uncompressedSize / this.flashWriteSize) * this.flashWriteSize;
    const timeoutMs = this.isStub
      ? DEFAULT_TIMEOUT_MS
      : timeoutPerMb(ERASE_WRITE_TIMEOUT_PER_MB_MS, eraseSize);
    const words = [
      ...u32le(eraseSize),
      ...u32le(numBlocks),
      ...u32le(this.flashWriteSize),
      ...u32le(address)
    ];
    // Among our four targets, only ESP32-C3 and ESP32-S3 ROMs expect the 5th encryption word
    // (0 = unencrypted); classic ESP32 and ESP32-C6 ROMs expect 4 words.
    if (!this.isStub && this.chip?.flashDeflBeginEncryptWord) words.push(...u32le(0));
    const payload = new Uint8Array(words);
    await this.checkCommand("enter compressed flash mode", ESP_FLASH_DEFL_BEGIN, payload, { timeoutMs, signal });
    return numBlocks;
  }

  async flashDeflBlock(block, seq, { timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const payload = new Uint8Array(16 + block.length);
    payload.set(u32le(block.length), 0);
    payload.set(u32le(seq), 4);
    payload.set(block, 16);
    const chk = checksum(block);
    for (let attempt = 1; attempt <= WRITE_BLOCK_ATTEMPTS; attempt++) {
      throwIfAborted(signal);
      try {
        await this.checkCommand(`write compressed flash block ${seq}`, ESP_FLASH_DEFL_DATA, payload, {
          chk,
          timeoutMs,
          signal
        });
        return;
      } catch (error) {
        if (
          signal?.aborted ||
          attempt === WRITE_BLOCK_ATTEMPTS ||
          NON_RETRYABLE_BLOCK_ERRORS.has(error?.name)
        ) {
          throw error;
        }
        this.transport.trace(`Compressed block ${seq} failed (${error?.message || error}); retrying.`);
        await this.delay(WRITE_BLOCK_RETRY_DELAY_MS, signal);
      }
    }
  }

  async flashDeflFinish(reboot = false, { timeoutMs = DEFAULT_TIMEOUT_MS, signal } = {}) {
    const payload = new Uint8Array(u32le(reboot ? 0 : 1));
    await this.checkCommand("leave compressed flash mode", ESP_FLASH_DEFL_END, payload, { timeoutMs, signal });
  }

  // Writes one or more flash images compressed with zlib deflate, leaving all image headers
  // untouched, then verifies every written region with ESP_SPI_FLASH_MD5.
  async writeFlash({
    fileArray,
    eraseAll = false,
    compress = true,
    reportProgress = null,
    signal
  } = {}) {
    if (!compress) {
      throw namedError("UnsupportedOptionError", "Only compressed writes are supported by EspSerialFlasher.");
    }
    if (!Array.isArray(fileArray)) throw new TypeError("fileArray must be an array.");
    for (let i = 0; i < fileArray.length; i++) {
      const part = fileArray[i];
      if (!part || !(part.data instanceof Uint8Array)) {
        throw new TypeError(`fileArray[${i}].data must be a Uint8Array.`);
      }
      if (!isUint32(part.address)) {
        throw new TypeError(`fileArray[${i}].address must be a 32-bit unsigned integer.`);
      }
      const paddedLength = part.data.length === 0 ? 0 : Math.ceil(part.data.length / 4) * 4;
      if (part.address + paddedLength > 0x100000000) {
        throw new RangeError(`fileArray[${i}] exceeds 32-bit flash address space.`);
      }
    }
    if (eraseAll) await this.eraseFlash({ signal });

    for (let fileIndex = 0; fileIndex < fileArray.length; fileIndex++) {
      throwIfAborted(signal);
      const { address, data } = fileArray[fileIndex];
      if (data.length === 0) continue;
      // Preserve image headers verbatim and pad to 4-byte alignment with 0xFF for flash writes/MD5.
      const padded = padTo(data, 4, 0xff);
      const expectedMd5 = md5Hex(padded);
      const compressed = await deflateZlib(padded, { signal });
      const blockInflatedSizes = await measureDeflatedBlockSizes(
        compressed,
        this.flashWriteSize,
        padded.length,
        { signal }
      );
      const blockBudgets = computeBlockInflatedBudgets(
        blockInflatedSizes,
        compressed.length,
        padded.length,
        this.flashWriteSize
      );
      const numBlocks = await this.flashDeflBegin(padded.length, compressed.length, address, { signal });
      reportProgress?.(fileIndex, 0, padded.length);
      let compressedWritten = 0;
      // Match esptool stub pipelining: block 0 starts at >=5 s, and each block/finish timeout
      // covers buffered and neighboring blocks' actual inflated byte counts.
      let lastTimeoutMs = this.isStub ? Math.max(DEFAULT_TIMEOUT_MS, 5000) : DEFAULT_TIMEOUT_MS;
      for (let seq = 0; seq < numBlocks; seq++) {
        throwIfAborted(signal);
        const start = seq * this.flashWriteSize;
        const end = Math.min(compressed.length, start + this.flashWriteSize);
        const chunk = compressed.subarray(start, end);
        const blockTimeoutMs = timeoutPerMb(ERASE_WRITE_TIMEOUT_PER_MB_MS, blockBudgets[seq]);
        const callTimeoutMs = this.isStub ? Math.max(lastTimeoutMs, blockTimeoutMs) : blockTimeoutMs;
        await this.flashDeflBlock(chunk, seq, { timeoutMs: callTimeoutMs, signal });
        lastTimeoutMs = blockTimeoutMs;
        compressedWritten += chunk.length;
        const reportedWritten = Math.min(
          padded.length,
          Math.round((compressedWritten / compressed.length) * padded.length)
        );
        reportProgress?.(fileIndex, reportedWritten, padded.length);
      }
      if (this.isStub) await this.flashDeflFinish(false, { timeoutMs: lastTimeoutMs, signal });
      this.log(`Wrote ${padded.length} bytes (${compressed.length} compressed) at 0x${address.toString(16)}.`);
      if (this.secureDownloadMode) {
        this.log("Cannot verify written data in Secure Download Mode.");
        continue;
      }
      const actualMd5 = await this.flashMd5sum(address, padded.length, { signal });
      if (actualMd5 !== expectedMd5) {
        throw namedError("FlashVerificationError", "MD5 of file does not match data in flash!");
      }
      this.log("Hash of data verified.");
    }
  }

  async after(mode = "hard_reset", { signal } = {}) {
    if (mode === "hard_reset") {
      this.log("Hard resetting...");
      // Avoid issuing serial register reads during teardown when USB-OTG was never queried.
      const usingUsbOtg = this.usingUsbOtg === true || (
        this.usingUsbOtg === null &&
        Boolean(this.chip?.usbOtgSupported) &&
        this.transport.getVid?.() === USB_VID_ESPRESSIF &&
        this.transport.getPid?.() === this.chip.imageChipId
      );
      await hardReset(this.transport, { signal, delay: this.delay, usingUsbOtg });
      return;
    }
    if (mode === "no_reset_stub" || mode === "no_reset") return;
    throw namedError("UnsupportedOptionError", `Unsupported reset mode: ${mode}`);
  }
}
