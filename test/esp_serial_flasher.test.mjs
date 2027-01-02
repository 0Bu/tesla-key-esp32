// Protocol and transport unit tests for docs/esp-serial-flasher.mjs across all four supported
// targets: ESP32, ESP32-C3, ESP32-C6, and ESP32-S3.
import assert from "node:assert/strict";
import { createHash, webcrypto } from "node:crypto";
import fs from "node:fs";
import test from "node:test";
import { inflateSync } from "node:zlib";

import {
  CHIP_DEFINITIONS,
  CHIP_DETECT_MAGIC_REG_ADDR,
  ESP_ERASE_FLASH,
  ESP_FLASH_DEFL_BEGIN,
  ESP_FLASH_DEFL_DATA,
  ESP_FLASH_DEFL_END,
  ESP_FLASH_WRITE_SIZE,
  ESP_FLASHER_STUB_VERSION,
  ESP_GET_SECURITY_INFO,
  ESP_MEM_BEGIN,
  ESP_MEM_DATA,
  ESP_MEM_END,
  ESP_READ_FLASH,
  ESP_READ_REG,
  ESP_ROM_RAM_BLOCK,
  ESP_SPI_FLASH_MD5,
  ESP_SYNC,
  ESP_USB_OTG_RAM_BLOCK,
  ESP_WRITE_REG,
  EspSerialFlasher,
  ROM_INVALID_RECV_MSG,
  SLIP_END,
  SLIP_ESC,
  SLIP_ESC_END,
  SLIP_ESC_ESC,
  SlipDecoder,
  USB_PID_JTAG_SERIAL,
  USB_VID_ESPRESSIF,
  WebSerialTransport,
  abortableDelay,
  checksum,
  classicReset,
  computeBlockInflatedBudgets,
  deflateZlib,
  fetchStubPayload,
  findChipById,
  findChipByMagic,
  hardReset,
  md5Bytes,
  md5Hex,
  measureDeflatedBlockSizes,
  padTo,
  slipEncode,
  usbJtagSerialReset,
  validateStubPayload
} from "../docs/esp-serial-flasher.mjs";

const noDelay = async () => {};
const u32le = (value) => [
  value & 0xff,
  (value >>> 8) & 0xff,
  (value >>> 16) & 0xff,
  (value >>> 24) & 0xff
];
const readU32le = (bytes, offset = 0) => (
  bytes[offset] |
  (bytes[offset + 1] << 8) |
  (bytes[offset + 2] << 16) |
  (bytes[offset + 3] << 24)
) >>> 0;
const sha256Hex = (bytes) => createHash("sha256").update(bytes).digest("hex");

function makeResponse(op, value = 0, data = new Uint8Array(0)) {
  const payload = new Uint8Array(8 + data.length);
  payload[0] = 0x01;
  payload[1] = op;
  payload[2] = data.length & 0xff;
  payload[3] = (data.length >>> 8) & 0xff;
  payload.set(u32le(value), 4);
  payload.set(data, 8);
  return slipEncode(payload);
}

function makeStatusResponse(op, value = 0, data = new Uint8Array(0), status = 0, code = 0) {
  const body = new Uint8Array(data.length + 2);
  body.set(data, 0);
  body[data.length] = status;
  body[data.length + 1] = code;
  return makeResponse(op, value, body);
}

function makeFakeStub() {
  const text = new Uint8Array(ESP_ROM_RAM_BLOCK + 128).fill(0xaa);
  const data = new Uint8Array(64).fill(0xbb);
  return {
    entry: 0x40379590,
    text_start: 0x40378000,
    text: Buffer.from(text).toString("base64"),
    data_start: 0x3fcb2dc4,
    data: Buffer.from(data).toString("base64"),
    bss_start: 0x3fca0000
  };
}

function createMockSerialPort({
  info = { usbVendorId: USB_VID_ESPRESSIF, usbProductId: USB_PID_JTAG_SERIAL },
  onPacket = () => [],
  onOpen = null,
  onSetSignals = null,
  initiallyOpen = false
} = {}) {
  let controller = null;
  let open = initiallyOpen;
  let readable = null;
  let writable = null;
  const rxDecoder = new SlipDecoder();
  const signals = [];
  const rawWrites = [];
  const calls = { opens: 0, closes: 0, openOptions: null };

  const enqueue = (bytes) => {
    if (controller) controller.enqueue(bytes instanceof Uint8Array ? bytes : Uint8Array.from(bytes));
  };

  const makeStreams = () => {
    readable = new ReadableStream({
      start(ctrl) { controller = ctrl; },
      cancel() { controller = null; }
    });
    writable = new WritableStream({
      async write(chunk) {
        const bytes = chunk instanceof Uint8Array ? chunk : Uint8Array.from(chunk);
        rawWrites.push(bytes);
        const frames = rxDecoder.push(bytes, { allowNoise: false });
        for (const frame of frames) {
          const replies = await onPacket(frame, enqueue);
          if (Array.isArray(replies)) {
            for (const reply of replies) enqueue(reply);
          }
        }
      }
    });
  };

  if (initiallyOpen) makeStreams();

  const port = {
    get readable() { return open ? readable : null; },
    get writable() { return open ? writable : null; },
    getInfo() { return info; },
    async open(options) {
      calls.opens++;
      calls.openOptions = options;
      if (onOpen) await onOpen(options);
      open = true;
      makeStreams();
    },
    async close() {
      calls.closes++;
      open = false;
      controller = null;
      readable = null;
      writable = null;
    },
    async setSignals(value) {
      signals.push(value);
      if (onSetSignals) await onSetSignals(value);
    }
  };
  return { port, signals, rawWrites, calls, enqueue };
}

function makeChipDeviceHandler(chip, {
  stubRunning = false,
  magicValue = chip.magicValues[0],
  securityInfo = !chip.usesMagicValue && !stubRunning,
  securityFlags = 0,
  shortSecurityInfo = false,
  flashId = 0x1640ef,
  macLow = 0x44332211,
  macHigh = 0x0000aabb,
  extraRegs = {},
  flashBytes = new Uint8Array(0x40000),
  uartDevBufNo = 0,
  failMd5 = false,
  failReadFlashMd5 = false,
  shortReadChunk = false,
  failDeflBlockOnce = null
} = {}) {
  let isStub = stubRunning;
  const commands = [];
  const regReads = [];
  const regWrites = [];
  const flashWrites = new Map();
  let currentDefl = null;
  let failedOnce = false;
  let pendingReadFlash = null;
  const spiRegs = new Map([
    [chip.spiRegBase + chip.spiUsrOffset, 0x80000000],
    [chip.spiRegBase + chip.spiUsr2Offset, 0x70000000],
    [chip.spiRegBase + chip.spiW0Offset, 0]
  ]);

  const regs = {
    [CHIP_DETECT_MAGIC_REG_ADDR]: magicValue,
    [chip.macEfuseReg]: macLow,
    [chip.macEfuseReg + 4]: macHigh,
    ...extraRegs
  };
  if (chip.uartDevBufNoReg !== undefined) regs[chip.uartDevBufNoReg] = uartDevBufNo;

  const makeReadChunk = () => {
    const { offset, length, blockSize, sent } = pendingReadFlash;
    let size = Math.min(blockSize, length - sent);
    if (shortReadChunk && sent === 0 && size > 1) size -= 1;
    const chunk = flashBytes.subarray(offset + sent, offset + sent + size);
    pendingReadFlash.sent += chunk.length;
    return slipEncode(chunk);
  };

  const onPacket = (frame) => {
    if (pendingReadFlash && frame.length === 4) {
      const acked = readU32le(frame, 0);
      if (acked < pendingReadFlash.length) return [makeReadChunk()];
      const actual = md5Bytes(flashBytes.subarray(pendingReadFlash.offset, pendingReadFlash.offset + pendingReadFlash.length));
      if (failReadFlashMd5) actual[0] ^= 0xff;
      pendingReadFlash = null;
      return [slipEncode(actual)];
    }

    const op = frame[1];
    const data = frame.subarray(8);
    commands.push({ op, data: new Uint8Array(data), isStub });

    if (op === ESP_SYNC) {
      const replyValue = isStub ? 0 : 0x20120707;
      return Array.from({ length: 8 }, () => makeStatusResponse(ESP_SYNC, replyValue));
    }
    if (op === ESP_GET_SECURITY_INFO) {
      if (!securityInfo) return [makeStatusResponse(ESP_GET_SECURITY_INFO, 0, new Uint8Array(0), 1, ROM_INVALID_RECV_MSG)];
      const body = new Uint8Array(shortSecurityInfo ? 12 : 20);
      body.set(u32le(securityFlags), 0);
      body[4] = 0;
      if (!shortSecurityInfo) {
        body.set(u32le(chip.imageChipId), 12);
        body.set(u32le(2), 16);
      }
      return [makeStatusResponse(ESP_GET_SECURITY_INFO, 0, body)];
    }
    if (op === ESP_READ_REG) {
      const addr = readU32le(data, 0);
      regReads.push(addr);
      if (addr === chip.spiRegBase) return [makeStatusResponse(ESP_READ_REG, 0)];
      if (addr === chip.spiRegBase + chip.spiW0Offset) return [makeStatusResponse(ESP_READ_REG, flashId)];
      if (spiRegs.has(addr)) return [makeStatusResponse(ESP_READ_REG, spiRegs.get(addr))];
      return [makeStatusResponse(ESP_READ_REG, regs[addr] ?? 0)];
    }
    if (op === ESP_WRITE_REG) {
      const addr = readU32le(data, 0);
      const value = readU32le(data, 4);
      regWrites.push({ addr, value });
      if (spiRegs.has(addr)) spiRegs.set(addr, value);
      return [makeStatusResponse(ESP_WRITE_REG, 0)];
    }
    if (op === ESP_MEM_BEGIN || op === ESP_MEM_DATA) {
      return [makeStatusResponse(op, 0)];
    }
    if (op === ESP_MEM_END) {
      isStub = true;
      return [makeStatusResponse(ESP_MEM_END, 0), slipEncode(Buffer.from("OHAI"))];
    }
    if (op === ESP_ERASE_FLASH) {
      flashBytes.fill(0xff);
      return [makeStatusResponse(ESP_ERASE_FLASH, 0)];
    }
    if (op === ESP_READ_FLASH) {
      const offset = readU32le(data, 0);
      const length = readU32le(data, 4);
      const blockSize = readU32le(data, 8);
      pendingReadFlash = { offset, length, blockSize, sent: 0 };
      return [makeStatusResponse(ESP_READ_FLASH, 0), makeReadChunk()];
    }
    if (op === ESP_FLASH_DEFL_BEGIN) {
      currentDefl = {
        wordCount: data.length / 4,
        eraseSize: readU32le(data, 0),
        numBlocks: readU32le(data, 4),
        blockSize: readU32le(data, 8),
        address: readU32le(data, 12),
        encryptWord: data.length >= 20 ? readU32le(data, 16) : null,
        chunks: []
      };
      return [makeStatusResponse(ESP_FLASH_DEFL_BEGIN, 0)];
    }
    if (op === ESP_FLASH_DEFL_DATA) {
      const seq = readU32le(data, 4);
      if (failDeflBlockOnce === seq && !failedOnce) {
        failedOnce = true;
        return [makeStatusResponse(ESP_FLASH_DEFL_DATA, 0, new Uint8Array(0), 1, 0x07)];
      }
      const chunk = data.subarray(16);
      assert.equal(readU32le(frame, 4), checksum(chunk), "deflate block checksum matches");
      currentDefl.chunks.push(new Uint8Array(chunk));
      if (!isStub && currentDefl.chunks.length === currentDefl.numBlocks) {
        const compressed = Buffer.concat(currentDefl.chunks.map((c) => Buffer.from(c)));
        const plain = new Uint8Array(inflateSync(compressed));
        flashBytes.set(plain, currentDefl.address);
        flashWrites.set(currentDefl.address, { plain, meta: currentDefl });
      }
      return [makeStatusResponse(ESP_FLASH_DEFL_DATA, 0)];
    }
    if (op === ESP_FLASH_DEFL_END) {
      if (currentDefl && currentDefl.chunks.length > 0) {
        const compressed = Buffer.concat(currentDefl.chunks.map((c) => Buffer.from(c)));
        const plain = new Uint8Array(inflateSync(compressed));
        flashBytes.set(plain, currentDefl.address);
        flashWrites.set(currentDefl.address, { plain, meta: currentDefl });
      }
      return [makeStatusResponse(ESP_FLASH_DEFL_END, 0)];
    }
    if (op === ESP_SPI_FLASH_MD5) {
      const addr = readU32le(data, 0);
      const size = readU32le(data, 4);
      const digest = md5Bytes(flashBytes.subarray(addr, addr + size));
      if (failMd5) digest[0] ^= 0xff;
      if (isStub) return [makeStatusResponse(ESP_SPI_FLASH_MD5, 0, digest)];
      const ascii = Buffer.from(Buffer.from(digest).toString("hex"), "ascii");
      return [makeStatusResponse(ESP_SPI_FLASH_MD5, 0, ascii)];
    }
    return [makeStatusResponse(op, 0, new Uint8Array(0), 1, ROM_INVALID_RECV_MSG)];
  };

  return { onPacket, commands, regReads, regWrites, flashWrites, spiRegs, getIsStub: () => isStub };
}

test("CHIP_DEFINITIONS matches all four targets' verified Espressif register contracts", () => {
  assert.deepEqual(CHIP_DEFINITIONS.map((c) => c.chipName), ["ESP32", "ESP32-C3", "ESP32-C6", "ESP32-S3"]);

  const esp32 = findChipById(0);
  assert.equal(esp32.chipName, "ESP32");
  assert.equal(esp32.usesMagicValue, true);
  assert.deepEqual(esp32.magicValues, [0x00f01d83]);
  assert.equal(esp32.efuseBase, 0x3ff5a000);
  assert.equal(esp32.macEfuseReg, 0x3ff5a004);
  assert.equal(esp32.spiRegBase, 0x3ff42000);
  assert.equal(esp32.spiUsrOffset, 0x1c);
  assert.equal(esp32.spiUsr2Offset, 0x24);
  assert.equal(esp32.spiMisoDlenOffset, 0x2c);
  assert.equal(esp32.spiW0Offset, 0x80);
  assert.equal(esp32.flashDeflBeginEncryptWord, false);
  assert.equal(esp32.usbOtgSupported, false);

  const c3 = findChipById(5);
  assert.deepEqual(c3.magicValues, [0x6921506f, 0x1b31506f, 0x4881606f, 0x4361606f]);
  assert.equal(c3.efuseBase, 0x60008800);
  assert.equal(c3.macEfuseReg, 0x60008844);
  assert.equal(c3.spiRegBase, 0x60002000);
  assert.equal(c3.spiW0Offset, 0x58);
  assert.equal(c3.flashDeflBeginEncryptWord, true);
  assert.equal(c3.usbOtgSupported, false);
  for (const magic of c3.magicValues) assert.equal(findChipByMagic(magic)?.chipName, "ESP32-C3");

  const c6 = findChipById(13);
  assert.deepEqual(c6.magicValues, [0x2ce0806f]);
  assert.equal(c6.efuseBase, 0x600b0800);
  assert.equal(c6.macEfuseReg, 0x600b0844);
  assert.equal(c6.spiRegBase, 0x60003000);
  assert.equal(c6.spiW0Offset, 0x58);
  assert.equal(c6.flashDeflBeginEncryptWord, false);
  assert.equal(c6.usbOtgSupported, false);

  const s3 = findChipById(9);
  assert.deepEqual(s3.magicValues, [0x00000009]);
  assert.equal(s3.efuseBase, 0x60007000);
  assert.equal(s3.macEfuseReg, 0x60007044);
  assert.equal(s3.spiRegBase, 0x60002000);
  assert.equal(s3.spiW0Offset, 0x58);
  assert.equal(s3.flashDeflBeginEncryptWord, true);
  assert.equal(s3.usbOtgSupported, true);
  assert.equal(s3.uartDevBufNoReg, 0x3fcef14c);
  assert.equal(s3.uartDevBufNoUsbOtg, 3);
});

test("SLIP encoding, decoding, banner panic capture, and frame-size cap", () => {
  const payload = Uint8Array.from([0x01, SLIP_END, 0x42, SLIP_ESC, 0x99]);
  const encoded = slipEncode(payload);
  assert.deepEqual(Array.from(encoded), [
    SLIP_END, 0x01, SLIP_ESC, SLIP_ESC_END, 0x42, SLIP_ESC, SLIP_ESC_ESC, 0x99, SLIP_END
  ]);

  const decoder = new SlipDecoder();
  // Empty delimiters (0xC0 0xC0) keep frame parsing aligned.
  assert.deepEqual(decoder.push(Uint8Array.from([SLIP_END, SLIP_END, 0xaa, SLIP_END])), [Uint8Array.from([0xaa])]);
  // Boot text is captured while allowNoise=true.
  decoder.push(Buffer.from("rst:0x1\r\nwaiting for download\r\n"), { allowNoise: true });
  assert.match(decoder.getBannerText(), /waiting for download/);
  // Panic message surfaces cleanly when noise arrives with allowNoise=false.
  const panicDecoder = new SlipDecoder();
  assert.throws(
    () => panicDecoder.push(Buffer.from("Guru Meditation Error: Core 0 panic'ed (IllegalInstruction)\r\n")),
    (err) => err.name === "SlipFramingError" && /IllegalInstruction/.test(err.message)
  );
  // Invalid escape byte rejected.
  const badEsc = new SlipDecoder();
  assert.throws(() => badEsc.push(Uint8Array.from([SLIP_END, SLIP_ESC, 0x00, SLIP_END])), { name: "SlipFramingError" });
  // Oversized unclosed frame is capped to prevent unbounded memory growth.
  const huge = new SlipDecoder();
  const chunk = new Uint8Array(256 * 1024 + 2);
  chunk[0] = SLIP_END;
  assert.throws(() => huge.push(chunk), { name: "SlipFramingError", message: /maximum size/ });
});

test("padTo, checksum, and md5Bytes/md5Hex satisfy RFC 1321 vectors", () => {
  assert.deepEqual(Array.from(padTo(Uint8Array.from([1, 2]), 4, 0xff)), [1, 2, 0xff, 0xff]);
  assert.equal(checksum(Uint8Array.from([0x10, 0x20])), 0xef ^ 0x10 ^ 0x20);
  for (const text of ["", "a", "abc", "message digest", "abcdefghijklmnopqrstuvwxyz"]) {
    const expected = createHash("md5").update(text).digest("hex");
    assert.equal(md5Hex(Buffer.from(text)), expected);
  }
});

test("fetchStubPayload loads and SHA-256-verifies all four real vendored esp-flasher-stub 2.2.0 files", async () => {
  for (const chip of CHIP_DEFINITIONS) {
    const diskPath = new URL(`../docs/${chip.stubPath.replace(/^\.\//, "")}`, import.meta.url);
    const bytes = fs.readFileSync(diskPath);
    assert.equal(sha256Hex(bytes), chip.stubSha256, `${chip.chipName} pinned hash matches disk`);
    const stub = await fetchStubPayload(chip, {
      cryptoImpl: webcrypto,
      fetchImpl: async (url, init) => {
        assert.equal(init.redirect, "error");
        assert.ok(url.endsWith(chip.stubPath.slice(1)));
        return { ok: true, status: 200, redirected: false, arrayBuffer: async () => bytes };
      }
    });
    assert.ok(validateStubPayload(stub, chip.chipName));
    if (stub.plugin_start_offset !== undefined) {
      assert.ok(Number.isInteger(stub.plugin_start_slots) && stub.plugin_start_slots > 0);
      const data = Buffer.from(stub.data, "base64");
      const start = stub.plugin_start_offset;
      const end = start + stub.plugin_start_slots * 4;
      assert.ok(start >= 0 && end <= data.length);
      assert.ok(data.subarray(start, end).every((byte) => byte === 0), `${chip.chipName} plugin_start[] must be zeroed`);
    }
    // Tampered stub fails SHA-256 check.
    const bad = new Uint8Array(bytes);
    bad[0] ^= 1;
    await assert.rejects(
      fetchStubPayload(chip, {
        cryptoImpl: webcrypto,
        fetchImpl: async () => ({ ok: true, status: 200, redirected: false, arrayBuffer: async () => bad })
      }),
      { name: "StubLoadError", message: /SHA-256 mismatch/ }
    );
  }
  const s3 = findChipById(9);
  await assert.rejects(
    fetchStubPayload(s3, {
      cryptoImpl: webcrypto,
      fetchImpl: async () => ({ ok: false, status: 404, redirected: false })
    }),
    { name: "StubLoadError", message: /HTTP 404/ }
  );
  await assert.rejects(
    fetchStubPayload(s3, {
      cryptoImpl: webcrypto,
      fetchImpl: async () => ({ ok: true, status: 200, redirected: true })
    }),
    { name: "StubLoadError", message: /redirect/ }
  );
  await assert.rejects(
    fetchStubPayload(s3, {
      cryptoImpl: null,
      fetchImpl: async () => ({ ok: true, status: 200, redirected: false, arrayBuffer: async () => new Uint8Array([123, 125]) })
    }),
    { name: "StubLoadError", message: /Web Crypto SHA-256/ }
  );
  const controller = new AbortController();
  controller.abort(new Error("cancelled"));
  await assert.rejects(fetchStubPayload(s3, { signal: controller.signal }), /cancelled/);
});

test("reset sequences match USB-Serial/JTAG, UART classic, and abort-safe hardReset", async () => {
  const events = [];
  const transport = {
    async setSignals(s) { events.push(["sig", s.dataTerminalReady, s.requestToSend]); }
  };
  const delay = async (ms) => { events.push(["delay", ms]); };
  await usbJtagSerialReset(transport, { delay });
  assert.deepEqual(events, [
    ["sig", false, false], ["delay", 100],
    ["sig", true, false], ["delay", 100],
    ["sig", true, true], ["sig", false, true], ["delay", 100],
    ["sig", false, false]
  ]);

  events.length = 0;
  await classicReset(transport, 50, { delay });
  assert.deepEqual(events, [
    ["sig", false, true], ["delay", 100],
    ["sig", true, false], ["delay", 50],
    ["sig", false, false]
  ]);

  // Aborting hardReset while EN is asserted still releases EN.
  events.length = 0;
  const ac = new AbortController();
  await assert.rejects(
    hardReset(transport, {
      signal: ac.signal,
      delay: async () => { ac.abort(Object.assign(new Error("stop"), { name: "AbortError" })); throw ac.signal.reason; }
    }),
    { name: "AbortError" }
  );
  assert.deepEqual(events, [["sig", false, true], ["sig", false, false]]);
});

test("connect, identifyChip, readMac, runStub, and readFlashId work across all four chips", async () => {
  for (const chip of CHIP_DEFINITIONS) {
    for (const stubRunning of [false, true]) {
      const handler = makeChipDeviceHandler(chip, { stubRunning, flashId: 0x1740ef });
      const info = chip.chipName === "ESP32"
        ? { usbVendorId: 0x10c4, usbProductId: 0xea60 }
        : { usbVendorId: USB_VID_ESPRESSIF, usbProductId: USB_PID_JTAG_SERIAL };
      const { port, calls } = createMockSerialPort({ info, onPacket: handler.onPacket });
      const transport = new WebSerialTransport(port);
      const flasher = new EspSerialFlasher({
        transport,
        loadStub: async () => makeFakeStub(),
        delay: noDelay
      });
      const result = await flasher.connect({ attempts: 2 });
      assert.equal(result.chipName, chip.chipName);
      assert.equal(result.mac, "aa:bb:44:33:22:11");
      assert.equal(result.isStub, true);
      assert.equal(result.flashId, 0x1740ef);
      assert.equal(await flasher.detectFlashSize({ flashId: result.flashId }), "8MB");
      assert.equal(calls.opens, 1);

      // Stub upload runs only when stub was not already active.
      assert.equal(handler.commands.some((c) => c.op === ESP_MEM_BEGIN), !stubRunning);
      assert.equal(handler.commands.some((c) => c.op === ESP_MEM_DATA), !stubRunning);
      assert.equal(handler.commands.some((c) => c.op === ESP_MEM_END), !stubRunning);

      // readFlashId uses chip-specific SPI register base and w0/usr offsets and restores old regs.
      assert.ok(handler.regReads.includes(chip.spiRegBase + chip.spiW0Offset), `${chip.chipName} SPI w0 read`);
      assert.ok(handler.regWrites.some((w) => w.addr === chip.spiRegBase + chip.spiMisoDlenOffset && w.value === 23));
      assert.ok(handler.regWrites.some((w) => w.addr === chip.spiRegBase + chip.spiUsrOffset && w.value === 0x80000000));
      assert.ok(handler.regWrites.some((w) => w.addr === chip.spiRegBase + chip.spiUsr2Offset && w.value === 0x70000000));

      // ESP32-S3-only USB-OTG register is never read on ESP32, C3, or C6.
      assert.equal(flasher.flashWriteSize, ESP_FLASH_WRITE_SIZE);
      await transport.disconnect();
      assert.equal(calls.closes, 1);
    }
  }
});

test("ESP32-S3 USB-OTG switches RAM block and flash write size to 0x800", async () => {
  const s3 = findChipById(9);
  const handler = makeChipDeviceHandler(s3, { uartDevBufNo: 3 });
  const { port } = createMockSerialPort({
    info: { usbVendorId: USB_VID_ESPRESSIF, usbProductId: s3.imageChipId },
    onPacket: handler.onPacket
  });
  const transport = new WebSerialTransport(port);
  const flasher = new EspSerialFlasher({ transport, loadStub: async () => makeFakeStub(), delay: noDelay });
  const result = await flasher.connect({ attempts: 2 });
  assert.equal(result.chipName, "ESP32-S3");
  assert.equal(flasher.ramBlockSize, ESP_USB_OTG_RAM_BLOCK);
  assert.equal(flasher.flashWriteSize, ESP_USB_OTG_RAM_BLOCK);
  await transport.disconnect();
});

test("silicon revision and chip descriptions match ESP32 ECO3, C3 v0.3/v1.x, C6, and S3 ECO0", async () => {
  const makeReader = (chip, regs) => ({
    chip,
    readReg: async (addr) => regs[addr] >>> 0
  });

  // Classic ESP32: rev v0.0, v1.1, v2.0, v3.0, v3.1, single-core, PICO-V3.
  const esp32 = findChipById(0);
  const esp32Cases = [
    [0, 0, 0, 0, 0, "ESP32-D0WDQ6 (revision v0.0)"],
    [1 << 15, (1 << 24) | 0, 0, 1, 1, "ESP32-D0WDQ6 (revision v1.1)"],
    [(1 << 15) | (1 << 9), 1 << 20, 0, 2, 0, "ESP32-D0WD (revision v2.0)"],
    [(1 << 15) | (1 << 9), 1 << 20, 1 << 31, 3, 0, "ESP32-D0WD-V3 (revision v3.0)"],
    [(1 << 15) | (1 << 9) | 1, (1 << 24) | (1 << 20), 1 << 31, 3, 1, "ESP32-S0WD-V3 (revision v3.1)"],
    [(1 << 15) | (5 << 9), 1 << 20, 1 << 31, 3, 0, "ESP32-PICO-V3 (revision v3.0)"]
  ];
  for (const [r3, r5, date, expMajor, expMinor, expDesc] of esp32Cases) {
    const reader = makeReader(esp32, {
      [esp32.efuseBase + 12]: r3,
      [esp32.efuseBase + 20]: r5,
      [esp32.apbCtrlDateReg]: date
    });
    assert.equal(await esp32.getMajorChipVersion(reader), expMajor);
    assert.equal(await esp32.getMinorChipVersion(reader), expMinor);
    assert.equal(await esp32.getChipDescription(reader), expDesc);
  }

  // ESP32-C3: v0.2, v0.3, v1.0, v1.1 (major/minor split prevents v1.0/v1.1 confusion with v0.0/v0.1).
  const c3 = findChipById(5);
  const c3Cases = [
    [2 << 18, 0, 0, 2, "ESP32-C3 (QFN32) (revision v0.2)"],
    [(1 << 21) | (3 << 18), 0, 0, 3, "ESP8685 (QFN28) (revision v0.3)"],
    [0, 1 << 24, 1, 0, "ESP32-C3 (QFN32) (revision v1.0)"],
    [1 << 18, 1 << 24, 1, 1, "ESP32-C3 (QFN32) (revision v1.1)"],
    [1 << 18, 1 << 23, 0, 9, "ESP32-C3 (QFN32) (revision v0.9)"]
  ];
  for (const [r12, r20, expMajor, expMinor, expDesc] of c3Cases) {
    const reader = makeReader(c3, {
      [c3.efuseBase + 0x44 + 12]: r12,
      [c3.efuseBase + 0x44 + 20]: r20
    });
    assert.equal(await c3.getMajorChipVersion(reader), expMajor);
    assert.equal(await c3.getMinorChipVersion(reader), expMinor);
    assert.equal(await c3.getChipDescription(reader), expDesc);
  }

  // ESP32-C6: major [23:22], minor [21:18], pkg [26:24].
  const c6 = findChipById(13);
  const c6Cases = [
    [2 << 18, 0, 2, 2, "ESP32-C6 (QFN40) (revision v0.2)"],
    [(1 << 24) | (1 << 22), 1, 0, 100, "ESP32-C6 (QFN32) (revision v1.0)"],
    [9 << 18, 0, 9, 9, "ESP32-C6 (QFN40) (revision v0.9)"]
  ];
  for (const [r12, expMajor, expMinor, expRev, expDesc] of c6Cases) {
    const c6Reader = makeReader(c6, { [c6.efuseBase + 0x44 + 12]: r12 });
    assert.equal(await c6.getMajorChipVersion(c6Reader), expMajor);
    assert.equal(await c6.getMinorChipVersion(c6Reader), expMinor);
    assert.equal(await c6.getChipRevision(c6Reader), expRev);
    assert.equal(await c6.getChipDescription(c6Reader), expDesc);
  }

  // ESP32-S3 ECO0 override vs v0.2.
  const s3 = findChipById(9);
  const eco0 = makeReader(s3, {
    [s3.efuseBase + 0x44 + 12]: 1 << 24,
    [s3.efuseBase + 0x44 + 20]: 1 << 24,
    [s3.efuseBlock2Addr + 16]: 1
  });
  assert.equal(await s3.getMajorChipVersion(eco0), 0);
  assert.equal(await s3.getMinorChipVersion(eco0), 0);
  assert.equal(await s3.getChipDescription(eco0), "ESP32-S3 (QFN56) (revision v0.0)");

  const v02 = makeReader(s3, {
    [s3.efuseBase + 0x44 + 12]: 2 << 18,
    [s3.efuseBase + 0x44 + 20]: 0,
    [s3.efuseBlock2Addr + 16]: 1
  });
  assert.equal(await s3.getMinorChipVersion(v02), 2);
  assert.equal(await s3.getChipDescription(v02), "ESP32-S3 (QFN56) (revision v0.2)");
});

test("flashDeflBegin sends 4 words to ESP32/C6 ROMs and 5 words to C3/S3 ROMs, and 4 words to all stubs", async () => {
  const expectedRomWordCounts = {
    ESP32: 4,
    "ESP32-C3": 5,
    "ESP32-C6": 4,
    "ESP32-S3": 5
  };
  for (const chip of CHIP_DEFINITIONS) {
    const handler = makeChipDeviceHandler(chip, { stubRunning: false, securityInfo: false });
    const { port } = createMockSerialPort({ onPacket: handler.onPacket });
    const transport = new WebSerialTransport(port);
    await transport.connect(115200);
    const flasher = new EspSerialFlasher({ transport, delay: noDelay });
    flasher.chip = chip;
    flasher.isStub = false;
    await flasher.flashDeflBegin(5000, 1000, 0x10000);
    const romCmd = handler.commands.find((c) => c.op === ESP_FLASH_DEFL_BEGIN);
    assert.equal(romCmd.data.length / 4, expectedRomWordCounts[chip.chipName], `${chip.chipName} ROM word count`);

    flasher.isStub = true;
    await flasher.flashDeflBegin(5000, 1000, 0x10000);
    const stubCmd = handler.commands.filter((c) => c.op === ESP_FLASH_DEFL_BEGIN)[1];
    assert.equal(stubCmd.data.length / 4, 4, `${chip.chipName} stub word count`);
    await transport.disconnect();
  }
});

test("writeFlash compresses, retries transient block errors, verifies MD5 (stub and ROM), and rejects bad options", async () => {
  const image = new Uint8Array(0x3003);
  for (let i = 0; i < image.length; i++) image[i] = (i * 31) & 0xff;
  const expectedPadded = padTo(image, 4, 0xff);

  // Stub mode (ESP32-C6) with one transient block checksum error that succeeds on retry.
  const c6 = findChipById(13);
  const stubHandler = makeChipDeviceHandler(c6, { stubRunning: true });
  const stubMock = createMockSerialPort({ onPacket: stubHandler.onPacket });
  const stubTransport = new WebSerialTransport(stubMock.port);
  const stubFlasher = new EspSerialFlasher({ transport: stubTransport, loadStub: async () => makeFakeStub(), delay: noDelay });
  await stubFlasher.connect({ attempts: 1 });
  const retryHandler = makeChipDeviceHandler(c6, { stubRunning: true, failDeflBlockOnce: 0 });
  const retryMock = createMockSerialPort({ onPacket: retryHandler.onPacket });
  const retryTransport = new WebSerialTransport(retryMock.port);
  const retryFlasher = new EspSerialFlasher({ transport: retryTransport, delay: noDelay });
  await retryTransport.connect(115200);
  retryFlasher.chip = c6;
  retryFlasher.isStub = true;
  const progress = [];
  await retryFlasher.writeFlash({
    fileArray: [{ address: 0x20000, data: image }],
    eraseAll: true,
    compress: true,
    reportProgress: (_idx, w, total) => progress.push([w, total])
  });
  assert.equal(retryHandler.commands.filter((c) => c.op === ESP_ERASE_FLASH).length, 1);
  assert.equal(retryHandler.commands.filter((c) => c.op === ESP_FLASH_DEFL_DATA).length, 2, "retried block 0 once");
  assert.equal(retryHandler.commands.filter((c) => c.op === ESP_FLASH_DEFL_END).length, 1);
  assert.deepEqual(Array.from(retryHandler.flashWrites.get(0x20000).plain), Array.from(expectedPadded));
  assert.equal(progress.at(-1)[0], expectedPadded.length);
  await retryTransport.disconnect();
  await stubTransport.disconnect();

  // ROM mode (classic ESP32): 4-word FLASH_DEFL_BEGIN and 32-byte ASCII MD5 response.
  const esp32 = findChipById(0);
  const romHandler = makeChipDeviceHandler(esp32, { stubRunning: false });
  const romMock = createMockSerialPort({ onPacket: romHandler.onPacket });
  const romTransport = new WebSerialTransport(romMock.port);
  await romTransport.connect(115200);
  const romLogs = [];
  const romFlasher = new EspSerialFlasher({
    transport: romTransport,
    onLog: (line) => romLogs.push(line.trim()),
    delay: noDelay
  });
  romFlasher.chip = esp32;
  romFlasher.isStub = false;
  await romFlasher.writeFlash({ fileArray: [{ address: 0x1000, data: image }], compress: true });
  assert.equal(romHandler.flashWrites.get(0x1000).meta.wordCount, 4);
  assert.equal(romHandler.commands.some((c) => c.op === ESP_FLASH_DEFL_END), false, "ROM mode omits FLASH_DEFL_END");
  assert.equal(romLogs.some((line) => line.startsWith("Writing at 0x")), false, "omits per-block percentage log spam");
  await romTransport.disconnect();

  // MD5 mismatch fails verification; compress:false is rejected.
  const badHandler = makeChipDeviceHandler(c6, { stubRunning: true, failMd5: true });
  const badMock = createMockSerialPort({ onPacket: badHandler.onPacket });
  const badTransport = new WebSerialTransport(badMock.port);
  await badTransport.connect(115200);
  const badFlasher = new EspSerialFlasher({ transport: badTransport, delay: noDelay });
  badFlasher.chip = c6;
  badFlasher.isStub = true;
  await assert.rejects(
    badFlasher.writeFlash({ fileArray: [{ address: 0x20000, data: image }], compress: false }),
    { name: "UnsupportedOptionError" }
  );
  await assert.rejects(
    badFlasher.writeFlash({ fileArray: [{ address: 0x20000, data: image }], compress: true }),
    { name: "FlashVerificationError" }
  );
  await badTransport.disconnect();
});

test("measureDeflatedBlockSizes and computeBlockInflatedBudgets handle delayed decompression and corruption", async () => {
  const data = new Uint8Array(ESP_FLASH_WRITE_SIZE * 3).fill(0x5a);
  const compressed = await deflateZlib(data);
  const sizes = await measureDeflatedBlockSizes(compressed, ESP_FLASH_WRITE_SIZE, data.length);
  assert.equal(sizes.reduce((a, b) => a + b, 0), data.length);
  await assert.rejects(
    measureDeflatedBlockSizes(compressed, ESP_FLASH_WRITE_SIZE, data.length + 1),
    { name: "CompressionError" }
  );
  const budgets = computeBlockInflatedBudgets([0, 0, 65536, 0, 0, 1024], 60000, 66560, 10000);
  assert.ok(budgets[0] >= 65536, "delayed emission propagates backward across zero-output blocks");
  assert.ok(budgets[4] >= 65536, "widening covers +/-2 neighbor blocks");
});

test("readFlash verifies chunking, ACK flow control, MD5, short chunks, and AbortSignal timeout", async () => {
  const flash = new Uint8Array(0x4000);
  for (let i = 0; i < flash.length; i++) flash[i] = (i * 17) & 0xff;
  const s3 = findChipById(9);

  const okHandler = makeChipDeviceHandler(s3, { stubRunning: true, flashBytes: flash });
  const okMock = createMockSerialPort({ onPacket: okHandler.onPacket });
  const okTransport = new WebSerialTransport(okMock.port);
  await okTransport.connect(115200);
  const okFlasher = new EspSerialFlasher({ transport: okTransport, delay: noDelay });
  okFlasher.chip = s3;
  okFlasher.isStub = true;
  const seen = [];
  const bytes = await okFlasher.readFlash(0x100, 0x250, {
    blockSize: 0x100,
    onProgress: (_chunk, received, total) => seen.push([received, total])
  });
  assert.deepEqual(Array.from(bytes), Array.from(flash.subarray(0x100, 0x350)));
  assert.deepEqual(seen, [[0x100, 0x250], [0x200, 0x250], [0x250, 0x250]]);
  await okTransport.disconnect();

  // MD5 mismatch fails.
  const badMd5Handler = makeChipDeviceHandler(s3, { stubRunning: true, flashBytes: flash, failReadFlashMd5: true });
  const badMd5Mock = createMockSerialPort({ onPacket: badMd5Handler.onPacket });
  const badMd5Transport = new WebSerialTransport(badMd5Mock.port);
  await badMd5Transport.connect(115200);
  const badMd5Flasher = new EspSerialFlasher({ transport: badMd5Transport, delay: noDelay });
  badMd5Flasher.chip = s3;
  badMd5Flasher.isStub = true;
  await assert.rejects(badMd5Flasher.readFlash(0, 0x100, { blockSize: 0x100 }), { name: "FlashVerificationError" });
  await badMd5Transport.disconnect();

  // Short intermediate chunk fails.
  const shortHandler = makeChipDeviceHandler(s3, { stubRunning: true, flashBytes: flash, shortReadChunk: true });
  const shortMock = createMockSerialPort({ onPacket: shortHandler.onPacket });
  const shortTransport = new WebSerialTransport(shortMock.port);
  await shortTransport.connect(115200);
  const shortFlasher = new EspSerialFlasher({ transport: shortTransport, delay: noDelay });
  shortFlasher.chip = s3;
  shortFlasher.isStub = true;
  await assert.rejects(shortFlasher.readFlash(0, 0x200, { blockSize: 0x100 }), { name: "FlashReadError" });
  await shortTransport.disconnect();

  // AbortSignal interrupts a stalled readFlash cleanly.
  const stalledMock = createMockSerialPort({
    onPacket: (frame, pushReply) => {
      if (frame[1] === ESP_READ_FLASH) {
        pushReply(makeStatusResponse(ESP_READ_FLASH, 0, new Uint8Array(0), 0, 0));
      }
    }
  });
  const stalledTransport = new WebSerialTransport(stalledMock.port);
  await stalledTransport.connect(115200);
  const stalledFlasher = new EspSerialFlasher({ transport: stalledTransport, delay: noDelay });
  stalledFlasher.chip = s3;
  stalledFlasher.isStub = true;
  const controller = new AbortController();
  setTimeout(() => controller.abort(new Error("read cancelled")), 20);
  await assert.rejects(
    stalledFlasher.readFlash(0, 0x100, { blockSize: 0x100, timeoutMs: 2000, signal: controller.signal }),
    /read cancelled/
  );
  await stalledTransport.disconnect();
});

test("WebSerialTransport contains synchronous getReader errors and releases open ports cleanly", async () => {
  let closes = 0;
  const port = {
    readable: {
      locked: false,
      getReader() { throw new Error("stream unavailable"); }
    },
    writable: { locked: false },
    getInfo() { return {}; },
    async close() { closes++; this.readable = null; this.writable = null; }
  };
  const transport = new WebSerialTransport(port);
  await transport.connect(115200);
  await assert.rejects(transport.readPacket({ timeoutMs: 200 }), /stream unavailable/);
  await transport.release();
  assert.equal(closes, 0, "release() keeps the port open");
  await transport.disconnect();
  assert.equal(closes, 1, "disconnect() closes the port");
});

test("WebSerialTransport handles AbortSignal during writeRaw and aborts stuck writer on disconnect", async () => {
  let aborted = false;
  let released = false;
  let closed = 0;
  let rejectWrite;
  const writer = {
    write: () => new Promise((_resolve, reject) => { rejectWrite = reject; }),
    abort: async (reason) => { aborted = true; rejectWrite?.(reason); },
    releaseLock: () => { released = true; }
  };
  let resolveRead;
  const port = {
    readable: {
      locked: false,
      getReader() {
        port.readable.locked = true;
        return {
          read: () => new Promise((resolve) => { resolveRead = resolve; }),
          cancel: async () => { resolveRead?.({ value: undefined, done: true }); },
          releaseLock() { port.readable.locked = false; }
        };
      }
    },
    writable: { locked: false, getWriter: () => writer },
    getInfo: () => ({}),
    close: async () => { closed++; port.readable = null; port.writable = null; }
  };
  const transport = new WebSerialTransport(port);
  await transport.connect(115200);
  const ac = new AbortController();
  const writing = transport.writeRaw(Uint8Array.from([1, 2, 3]), { signal: ac.signal });
  ac.abort(Object.assign(new Error("timeout"), { name: "AbortError" }));
  await assert.rejects(writing, { name: "AbortError" });
  await transport.disconnect();
  assert.equal(aborted, true);
  assert.equal(released, true);
  assert.equal(closed, 1);
});

test("readFlash rejects offset+length beyond 32-bit space while allowing up to 0x100000000", async () => {
  const s3 = findChipById(9);
  const transport = {
    getVid: () => USB_VID_ESPRESSIF,
    getPid: () => USB_PID_JTAG_SERIAL,
    writePacket: async () => {},
    readPacket: async () => new Uint8Array(0),
    flushInput() {},
    trace() {}
  };
  const flasher = new EspSerialFlasher({ transport, delay: noDelay });
  flasher.chip = s3;
  flasher.isStub = true;
  await assert.rejects(flasher.readFlash(0xffffffff, 2), RangeError);
  assert.equal((await flasher.readFlash(0xffffffff, 0)).length, 0);
});

test("setSignals preserves cache on failure, readFlash uses maxInFlight=1 on USB-Serial/JTAG, and after(hard_reset) skips register I/O", async () => {
  // 1. setSignals cache does not drift when port.setSignals rejects.
  let failNext = true;
  const seenSignals = [];
  const sigPort = {
    getInfo: () => ({}),
    async setSignals(value) {
      if (failNext) {
        failNext = false;
        throw new Error("line control failed");
      }
      seenSignals.push(value);
    }
  };
  const sigTransport = new WebSerialTransport(sigPort);
  await assert.rejects(sigTransport.setDTR(true), /line control failed/);
  assert.equal(sigTransport.dtr, false);
  await sigTransport.setRTS(true);
  assert.deepEqual(seenSignals, [{ dataTerminalReady: false, requestToSend: true }]);
  assert.equal(sigTransport.rts, true);

  // 2. readFlash defaults maxInFlight=1 on USB-Serial/JTAG and 4 on UART bridges.
  const s3 = findChipById(9);
  for (const [info, expectedMaxInFlight] of [
    [{ usbVendorId: USB_VID_ESPRESSIF, usbProductId: USB_PID_JTAG_SERIAL }, 1],
    [{ usbVendorId: 0x1a86, usbProductId: 0x55d3 }, 4]
  ]) {
    const handler = makeChipDeviceHandler(s3, { stubRunning: true, flashBytes: new Uint8Array(0x400).fill(0x22) });
    const mock = createMockSerialPort({ info, onPacket: handler.onPacket });
    const transport = new WebSerialTransport(mock.port);
    await transport.connect(115200);
    const flasher = new EspSerialFlasher({ transport, delay: noDelay });
    flasher.chip = s3;
    flasher.isStub = true;
    await flasher.readFlash(0, 0x100, { blockSize: 0x100 });
    const cmd = handler.commands.find((c) => c.op === ESP_READ_FLASH);
    assert.equal(readU32le(cmd.data, 12), expectedMaxInFlight);
    await transport.disconnect();
  }

  // 3. after("hard_reset") never issues register reads when usingUsbOtg was not queried.
  let regReadAttempted = false;
  const resetSignals = [];
  const teardownFlasher = new EspSerialFlasher({
    transport: {
      getVid: () => undefined,
      getPid: () => undefined,
      setSignals: async (s) => resetSignals.push(s)
    },
    delay: noDelay
  });
  teardownFlasher.chip = s3;
  teardownFlasher.readReg = async () => { regReadAttempted = true; return 0; };
  await teardownFlasher.after("hard_reset");
  assert.equal(regReadAttempted, false);
  assert.deepEqual(resetSignals, [
    { dataTerminalReady: false, requestToSend: true },
    { dataTerminalReady: false, requestToSend: false }
  ]);
});

test("fail-closed stub fetch streaming, 32-bit writeFlash bounds, stub-required guards, reset abort, and open-order logging", async () => {
  const s3 = findChipById(9);

  // 1. fetchStubPayload fails closed on missing stubSha256, response.url mismatch, and oversized stream.
  await assert.rejects(
    fetchStubPayload({ ...s3, stubSha256: "" }, { cryptoImpl: webcrypto, fetchImpl: async () => ({ ok: true }) }),
    { name: "StubLoadError", message: /Missing pinned SHA-256/ }
  );
  await assert.rejects(
    fetchStubPayload(s3, {
      cryptoImpl: webcrypto,
      fetchImpl: async () => ({ ok: true, status: 200, redirected: false, url: "https://evil.example/stub.json" })
    }),
    { name: "StubLoadError", message: /Unexpected response URL/ }
  );
  let streamCancelled = false;
  await assert.rejects(
    fetchStubPayload(s3, {
      cryptoImpl: webcrypto,
      fetchImpl: async (url) => ({
        ok: true,
        status: 200,
        redirected: false,
        url,
        body: {
          getReader() {
            let sent = 0;
            return {
              async read() {
                sent += 1;
                if (sent <= 5) return { value: new Uint8Array(64 * 1024), done: false };
                return { value: undefined, done: true };
              },
              async cancel() { streamCancelled = true; },
              releaseLock() {}
            };
          }
        }
      })
    }),
    { name: "StubLoadError", message: /Invalid flasher stub size/ }
  );
  assert.equal(streamCancelled, true, "cancels oversized stub stream immediately");

  // 2. writeFlash enforces 32-bit address and range bounds; eraseFlash/readFlash require running stub.
  const bareFlasher = new EspSerialFlasher({
    transport: { getVid: () => undefined, getPid: () => undefined },
    delay: noDelay
  });
  bareFlasher.chip = s3;
  bareFlasher.isStub = false;
  await assert.rejects(
    bareFlasher.writeFlash({ fileArray: [{ address: 0x100000000, data: new Uint8Array(4) }] }),
    TypeError
  );
  await assert.rejects(
    bareFlasher.writeFlash({ fileArray: [{ address: 0xfffffffc, data: new Uint8Array(8) }] }),
    RangeError
  );
  await assert.rejects(bareFlasher.eraseFlash(), { name: "StubRequiredError" });
  await assert.rejects(bareFlasher.readFlash(0, 0x100), { name: "StubRequiredError" });

  // 3. Invalid base64 in custom loadStub surfaces as StubLoadError (not raw DOMException).
  const badBase64Flasher = new EspSerialFlasher({
    transport: { getVid: () => undefined, getPid: () => undefined },
    loadStub: async () => ({ entry: 1, text_start: 0x40000000, data_start: 0x3fc00000, text: "!!!", data: "AAAA" }),
    delay: noDelay
  });
  badBase64Flasher.chip = s3;
  badBase64Flasher.usingUsbOtg = false;
  await assert.rejects(badBase64Flasher.runStub(), { name: "StubLoadError" });

  // 4. usbJtagSerialReset and classicReset release RTS in finally when aborted mid-sequence.
  for (const [name, fn] of [
    ["usbJtagSerialReset", (t, opts) => usbJtagSerialReset(t, opts)],
    ["classicReset", (t, opts) => classicReset(t, 50, opts)]
  ]) {
    const signals = [];
    const ac = new AbortController();
    const fakeTransport = {
      async setSignals(sig) {
        signals.push(sig);
        if (sig.requestToSend && !ac.signal.aborted) ac.abort(new Error("reset aborted"));
      }
    };
    await assert.rejects(fn(fakeTransport, { signal: ac.signal, delay: abortableDelay }), /reset aborted/, name);
    assert.deepEqual(signals.at(-1), { dataTerminalReady: false, requestToSend: false }, `${name} releases RTS`);
  }

  // 5. connect() logs "Connecting..." only after port.open() succeeds.
  const openErrorLogs = [];
  const busyTransport = new WebSerialTransport({
    async open() {
      const err = new Error("Failed to open serial port.");
      err.name = "NetworkError";
      throw err;
    },
    getInfo() { return {}; }
  });
  const busyFlasher = new EspSerialFlasher({
    transport: busyTransport,
    onLog: (line) => openErrorLogs.push(line),
    delay: noDelay
  });
  await assert.rejects(busyFlasher.connect({ attempts: 1 }), { name: "NetworkError" });
  assert.deepEqual(openErrorLogs, [], "no stray Connecting... line when port.open() fails");

  // 6. Stub 0xff (ESP_CMD_NOT_IMPLEMENTED) short-circuits getSecurityInfo without retrying 12-byte read.
  let secCalls = 0;
  const stubSecMock = createMockSerialPort({
    onPacket: (frame, pushReply) => {
      if (frame[1] === ESP_GET_SECURITY_INFO) {
        secCalls++;
        pushReply(makeStatusResponse(ESP_GET_SECURITY_INFO, 0, new Uint8Array(0), 1, 0xff));
      } else if (frame[1] === ESP_READ_REG) {
        pushReply(makeStatusResponse(ESP_READ_REG, s3.magicValues[0], new Uint8Array(0), 0, 0));
      }
    }
  });
  const stubSecTransport = new WebSerialTransport(stubSecMock.port);
  await stubSecTransport.connect(115200);
  const stubSecFlasher = new EspSerialFlasher({ transport: stubSecTransport, delay: noDelay });
  const identified = await stubSecFlasher.identifyChip();
  assert.equal(identified.chipName, "ESP32-S3");
  assert.equal(secCalls, 1, "does not retry 12-byte GET_SECURITY_INFO on stub 0xff");
  await stubSecTransport.disconnect();
});
