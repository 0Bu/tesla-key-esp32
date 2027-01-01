import { EspSerialFlasher, WebSerialTransport } from "./esp-serial-flasher.mjs";
import { attachWebInstaller } from "./web-installer.mjs";

export function bootstrapInstaller({
  documentImpl = globalThis.document,
  locationImpl = globalThis.location,
  navigatorImpl = globalThis.navigator,
  SerialPortCtor = globalThis.SerialPort
} = {}) {
  if (!documentImpl || !locationImpl) return null;
  const root = documentImpl.getElementById("web-installer");
  if (!root) return null;
  const controller = attachWebInstaller({
    root,
    serial: navigatorImpl && navigatorImpl.serial,
    SerialPortCtor,
    FlasherCtor: EspSerialFlasher,
    TransportCtor: WebSerialTransport,
    locationImpl,
    // ?trace adds the flasher's packet trace to the log.
    trace: new URLSearchParams(locationImpl.search).has("trace")
  });
  // A single port this page is already paired with reconnects without the chooser; checking it
  // restarts the board through its bootloader.
  controller.ready.then(() => controller.reconnectPaired());
  return controller;
}

bootstrapInstaller();
