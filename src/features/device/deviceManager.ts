import { useSyncExternalStore } from 'react';
import { ScanMode, State } from 'react-native-ble-plx';
import type { Device, Subscription } from 'react-native-ble-plx';
import {
  BLE_UNAVAILABLE_MESSAGE,
  ensureBlePoweredOn,
  getBleDeviceName,
  getBleManager,
  requestBlePermissions,
} from './ble';
import { loadS400BindKey } from './bindKeyStore';
import { getDeviceSessionSnapshot, setConnectedBleDevice, setDeviceNotice } from './deviceSession';
import { setDeviceDisabledHandler, stopTrackingDevice, trackConnectedDevice } from './deviceRegistry';
import { DEVICE_DISABLED_MESSAGE } from './deviceRegistryPayload';
import {
  forgetRememberedDevice,
  pauseAutoReconnectFor,
  rememberConnectedDevice,
} from './lastDeviceStore';
import {
  handleS400Advertisement,
  handleS400ManufacturerData,
  resetAdvertisementCache,
  setDeviceMacAddress,
  startMonitoringWeightScale,
  stopMonitoringWeightScale,
} from './weightScale';
import {
  SMARTGROWTH_COMMANDS,
  SMARTGROWTH_CONTROL_CHAR_UUID,
  SMARTGROWTH_SERVICE_UUID,
  encodeSmartGrowthCommand,
  getSmartGrowthDeviceInfo,
  isSmartGrowthName,
} from './smartGrowth';
import { loadSensorHeight } from './sensorHeightStore';

// BLE lifecycle lives here (app-wide), not inside a screen, so readings keep
// flowing after the operator leaves the device screen. One phone : one device.

const DISCOVERY_DURATION_MS = 7000;
const S400_CONNECT_TIMEOUT_MS = 6000;
const GATT_CONNECT_TIMEOUT_MS = 10000;
// Android often drops the first GATT connect right after a scan stops; a short
// pause and a retry (after releasing the half-open link) usually succeed.
const SCAN_SETTLE_MS = 300;
const MANUAL_CONNECT_ATTEMPTS = 3;
const CONNECT_RETRY_DELAY_MS = 700;
const RECONNECT_SCAN_DURATION_MS = 5000;
const BROADCAST_RECEIVING_MESSAGE = 'Menerima broadcast data S400 (service data terdeteksi).';

export type DetectedDevice = {
  id: string;
  name: string;
  isConnected: boolean;
};

export type ConnectionMode = 'gatt' | 'broadcast';

/** What the connected device can report. */
export type ConnectedDeviceKind = 'smartgrowth' | 'standard' | 's400' | 'unknown';

export type DeviceManagerState = {
  isScanning: boolean;
  detectedDevices: DetectedDevice[];
  busyDeviceId: string | null;
  busyAction: 'connect' | 'disconnect' | null;
  message: string | null;
  connectionMode: ConnectionMode | null;
  deviceKind: ConnectedDeviceKind | null;
};

type ScanKind = 'discovery' | 'listen';

let state: DeviceManagerState = {
  isScanning: false,
  detectedDevices: [],
  busyDeviceId: null,
  busyAction: null,
  message: null,
  connectionMode: null,
  deviceKind: null,
};

const stateListeners = new Set<() => void>();

let initialized = false;
let activeScan: ScanKind | null = null;
let discoveryTimeout: ReturnType<typeof setTimeout> | null = null;
let disconnectSubscription: Subscription | null = null;
let pendingDisabledDeviceId: string | null = null;

export function isLikelyS400Device(name: string) {
  return /s400|xmtzc/i.test(name);
}

function setState(patch: Partial<DeviceManagerState>) {
  state = { ...state, ...patch };
  for (const listener of stateListeners) {
    listener();
  }
}

function markConnected(deviceId: string | null, name?: string) {
  const devices = state.detectedDevices.map(device => ({
    ...device,
    isConnected: device.id === deviceId,
  }));
  // Auto-reconnect connects without a discovery scan; list the device anyway so
  // the device screen can show it and offer "Putuskan".
  if (deviceId && !devices.some(device => device.id === deviceId)) {
    devices.push({ id: deviceId, name: name ?? deviceId, isConnected: true });
  }
  setState({ detectedDevices: devices });
}

function readServiceData(device: Device) {
  return (device as unknown as { serviceData?: Record<string, string> }).serviceData ?? null;
}

function ensureInitialized() {
  if (initialized) {
    return;
  }
  initialized = true;
  setDeviceDisabledHandler(handleDeviceDisabled);

  const manager = getBleManager();
  if (!manager) {
    return;
  }

  manager.onStateChange(bleState => {
    if (bleState === State.PoweredOn) {
      return;
    }

    activeScan = null;
    clearDiscoveryTimeout();
    if (getDeviceSessionSnapshot().connectedDeviceId) {
      handleConnectionLost('Bluetooth dimatikan. Koneksi perangkat terputus.');
    } else if (state.isScanning) {
      setState({ isScanning: false });
    }
  }, false);
}

function clearDiscoveryTimeout() {
  if (discoveryTimeout) {
    clearTimeout(discoveryTimeout);
    discoveryTimeout = null;
  }
}

async function stopScan() {
  activeScan = null;
  try {
    await getBleManager()?.stopDeviceScan();
  } catch {
    // no-op
  }
}

function needsBroadcastListen() {
  return getDeviceSessionSnapshot().connectedDeviceId !== null && state.connectionMode === 'broadcast';
}

// Android throttles apps that start scans too often (~5 per 30s), so a scan is
// only restarted when its kind actually changes.
async function startListenScan() {
  if (activeScan === 'listen') {
    return;
  }

  await stopScan();
  const connectedId = getDeviceSessionSnapshot().connectedDeviceId;
  const manager = getBleManager();
  if (!connectedId || !manager) {
    return;
  }

  try {
    await manager.startDeviceScan(
      null,
      { allowDuplicates: true, scanMode: ScanMode.LowLatency },
      (error, scannedDevice) => {
        if (error) {
          activeScan = null;
          setState({
            message: state.message ?? `Scan broadcast gagal: ${error.message || 'unknown error'}`,
          });
          return;
        }

        // Ignore every other advertiser nearby; only the connected scale matters.
        if (!scannedDevice || scannedDevice.id !== connectedId) {
          return;
        }

        const hasManufacturerPacket = handleS400ManufacturerData(
          scannedDevice.id,
          scannedDevice.manufacturerData,
        );
        const isS400Packet = handleS400Advertisement(scannedDevice.id, readServiceData(scannedDevice));

        if ((isS400Packet || hasManufacturerPacket) && state.message !== BROADCAST_RECEIVING_MESSAGE) {
          setState({ message: BROADCAST_RECEIVING_MESSAGE });
        }
      },
    );
    activeScan = 'listen';
  } catch (error) {
    activeScan = null;
    setState({
      message: error instanceof Error ? error.message : 'Gagal memulai scan broadcast perangkat.',
    });
  }
}

// The school admin disabled this device in the registry: drop the connection.
// Manual input is unaffected; the notice stays visible until the next connect.
function handleDeviceDisabled(deviceId: string) {
  if (state.busyAction === 'connect' && state.busyDeviceId === deviceId) {
    // Registry answered before connectDevice() finished; apply it right after.
    pendingDisabledDeviceId = deviceId;
    return;
  }
  if (getDeviceSessionSnapshot().connectedDeviceId !== deviceId || state.busyDeviceId) {
    return;
  }
  forgetRememberedDevice(deviceId);
  disconnectDevice(deviceId, { message: DEVICE_DISABLED_MESSAGE, reason: 'disabled' })
    .catch(() => undefined)
    .finally(() => setDeviceNotice(DEVICE_DISABLED_MESSAGE));
}

function handleConnectionLost(message: string) {
  const { connectedDeviceId } = getDeviceSessionSnapshot();
  if (connectedDeviceId) {
    stopMonitoringWeightScale(connectedDeviceId);
    stopTrackingDevice(connectedDeviceId);
  }
  disconnectSubscription?.remove();
  disconnectSubscription = null;
  if (activeScan === 'listen') {
    stopScan();
  }

  setConnectedBleDevice(null);
  markConnected(null);
  setState({
    busyAction: null,
    busyDeviceId: null,
    connectionMode: null,
    deviceKind: null,
    message,
  });
}

function watchDisconnect(deviceId: string, deviceName: string) {
  disconnectSubscription?.remove();
  const manager = getBleManager();
  if (!manager) {
    return;
  }
  disconnectSubscription = manager.onDeviceDisconnected(deviceId, () => {
    disconnectSubscription?.remove();
    disconnectSubscription = null;

    // S400 readings come from advertisements, so losing GATT is not fatal.
    if (isLikelyS400Device(deviceName) && getDeviceSessionSnapshot().connectedDeviceId === deviceId) {
      setState({ connectionMode: 'broadcast' });
      startListenScan();
      return;
    }

    handleConnectionLost(`Koneksi ke ${deviceName} terputus.`);
  });
}

export async function scanDevices() {
  ensureInitialized();
  const manager = getBleManager();
  if (!manager) {
    setState({ isScanning: false, message: BLE_UNAVAILABLE_MESSAGE });
    return;
  }

  clearDiscoveryTimeout();
  await stopScan();

  const hasPermission = await requestBlePermissions();
  if (!hasPermission) {
    setState({ message: 'Izin Bluetooth belum diberikan, jadi pemindaian tidak bisa dimulai.' });
    return;
  }

  const isBluetoothReady = await ensureBlePoweredOn();
  if (!isBluetoothReady) {
    setState({ message: 'Bluetooth belum aktif. Nyalakan Bluetooth lalu coba scan lagi.' });
    if (needsBroadcastListen()) {
      startListenScan();
    }
    return;
  }

  setState({
    isScanning: true,
    message: null,
    detectedDevices: state.detectedDevices.filter(device => device.isConnected),
  });

  const connectedId = getDeviceSessionSnapshot().connectedDeviceId;

  try {
    await manager.startDeviceScan(null, { scanMode: ScanMode.LowLatency }, (error, device) => {
      if (error) {
        clearDiscoveryTimeout();
        stopScan();
        setState({
          isScanning: false,
          message: error.message || 'Pemindaian Bluetooth gagal dijalankan.',
        });
        return;
      }

      if (!device) {
        return;
      }

      // Discovery keeps feeding the connected S400 so readings don't pause.
      if (device.id === connectedId) {
        handleS400ManufacturerData(device.id, device.manufacturerData);
        handleS400Advertisement(device.id, readServiceData(device));
      }

      const deviceName = getBleDeviceName(device);
      const existing = state.detectedDevices.find(item => item.id === device.id);

      // Advertisements repeat many times per second; only re-render on real changes.
      if (existing?.name === deviceName) {
        return;
      }

      setDeviceMacAddress(device.id, device.id);
      if (isLikelyS400Device(deviceName)) {
        // Prefetch the per-scale bind key so the device screen can show its state.
        loadS400BindKey(device.id).catch(() => undefined);
      }
      setState({
        detectedDevices: existing
          ? state.detectedDevices.map(item =>
              item.id === device.id ? { ...item, name: deviceName } : item,
            )
          : [...state.detectedDevices, { id: device.id, name: deviceName, isConnected: false }],
      });
    });
    activeScan = 'discovery';
  } catch (error) {
    setState({
      isScanning: false,
      message: error instanceof Error ? error.message : 'Pemindaian Bluetooth gagal dimulai.',
    });
    return;
  }

  discoveryTimeout = setTimeout(() => {
    discoveryTimeout = null;
    setState({
      isScanning: false,
      message:
        state.message ?? 'Pemindaian selesai. Pilih satu perangkat BLT yang ingin dihubungkan.',
    });
    if (needsBroadcastListen()) {
      startListenScan();
    } else {
      stopScan();
    }
  }, DISCOVERY_DURATION_MS);
}

export async function connectDevice(deviceId: string) {
  await connectDeviceInternal(deviceId, { auto: false });
}

type ConnectOptions = {
  /** Background auto-reconnect: quiet on failure, never S400. */
  auto: boolean;
  name?: string | null;
};

function wait(ms: number) {
  return new Promise<void>(resolve => setTimeout(resolve, ms));
}

// Closes a GATT link left half-open by a failed connect. Android keeps it
// otherwise, and every later connect fails until Bluetooth is toggled.
async function releaseFailedConnection(deviceId: string) {
  stopMonitoringWeightScale(deviceId);
  disconnectSubscription?.remove();
  disconnectSubscription = null;
  await getBleManager()?.cancelDeviceConnection(deviceId).catch(() => undefined);
  if (getDeviceSessionSnapshot().connectedDeviceId === deviceId) {
    setConnectedBleDevice(null);
    markConnected(null);
  }
}

async function connectDeviceInternal(deviceId: string, options: ConnectOptions): Promise<boolean> {
  const attempts = options.auto ? 1 : MANUAL_CONNECT_ATTEMPTS;
  for (let attempt = 1; attempt < attempts; attempt++) {
    const result = await connectDeviceOnce(deviceId, options, false);
    if (result !== 'retry') {
      return result;
    }
    await wait(CONNECT_RETRY_DELAY_MS);
  }
  return (await connectDeviceOnce(deviceId, options, true)) === true;
}

async function connectDeviceOnce(
  deviceId: string,
  options: ConnectOptions,
  lastAttempt: boolean,
): Promise<boolean | 'retry'> {
  ensureInitialized();
  if (getDeviceSessionSnapshot().connectedDeviceId || state.busyDeviceId) {
    return false;
  }

  const manager = getBleManager();
  if (!manager) {
    if (!options.auto) {
      setState({ message: BLE_UNAVAILABLE_MESSAGE });
    }
    return false;
  }

  const fallbackName =
    state.detectedDevices.find(item => item.id === deviceId)?.name ?? options.name ?? deviceId;
  if (options.auto && isLikelyS400Device(fallbackName)) {
    return false;
  }

  clearDiscoveryTimeout();
  setState({
    busyAction: 'connect',
    busyDeviceId: deviceId,
    ...(options.auto ? {} : { message: null }),
  });

  const isS400 = isLikelyS400Device(fallbackName);
  try {
    await stopScan();
    await wait(SCAN_SETTLE_MS);
    if (!isS400 && (await manager.isDeviceConnected(deviceId).catch(() => false))) {
      // Left over from an earlier failed attempt or app session.
      await manager.cancelDeviceConnection(deviceId).catch(() => undefined);
    }
    setDeviceMacAddress(deviceId, deviceId);
    resetAdvertisementCache(deviceId);
    if (isS400) {
      await loadS400BindKey(deviceId).catch(() => null);
    }

    const device = isS400
      ? await manager
          .connectToDevice(deviceId, { timeout: S400_CONNECT_TIMEOUT_MS })
          .catch(() => null)
      : await manager.connectToDevice(deviceId, {
          timeout: GATT_CONNECT_TIMEOUT_MS,
          refreshGatt: 'OnConnected',
        });

    if (!device && isS400) {
      setConnectedBleDevice({ id: deviceId, name: fallbackName });
      markConnected(deviceId, fallbackName);
      setState({
        connectionMode: 'broadcast',
        deviceKind: 's400',
        message: 'S400 aktif dalam mode broadcast. Menunggu paket iklan untuk pembacaan berat.',
      });
      trackConnectedDevice({ bleId: deviceId, name: fallbackName, kindHint: 's400' });
      await startListenScan();
      return true;
    }

    if (!device) {
      throw new Error('Perangkat tidak bisa dihubungkan.');
    }

    const deviceName = getBleDeviceName(device);
    setConnectedBleDevice({ id: device.id, name: deviceName });
    watchDisconnect(device.id, deviceName);

    const deviceIsS400 = isLikelyS400Device(deviceName);
    if (deviceIsS400 && deviceName !== fallbackName) {
      await loadS400BindKey(device.id).catch(() => null);
    }
    // Before the first frame, which needs it to turn a distance into a height.
    await loadSensorHeight(device.id);
    const monitorKind = deviceIsS400 ? null : await startMonitoringWeightScale(device);
    markConnected(deviceId, deviceName);

    const connectedKind: ConnectedDeviceKind = deviceIsS400 ? 's400' : (monitorKind ?? 'unknown');
    // SmartGrowth Device Info (serial/firmware) is read while monitoring starts,
    // so it is included here; the serial is the stable registry key.
    const deviceInfo = monitorKind === 'smartgrowth' ? getSmartGrowthDeviceInfo(device.id) : null;
    trackConnectedDevice({
      bleId: device.id,
      name: deviceName,
      kindHint: connectedKind,
      serial: deviceInfo?.serial,
      firmwareVersion: deviceInfo?.firmwareVersion,
    });
    if (!deviceIsS400) {
      // Remember for auto-reconnect; a manual connect also lifts a "Putuskan" pause.
      rememberConnectedDevice({ bleId: device.id, name: deviceName, kind: connectedKind });
    }

    if (deviceIsS400 || !monitorKind) {
      // No GATT weight notifications: fall back to reading advertisements.
      setState({ connectionMode: 'broadcast', deviceKind: connectedKind });
      await startListenScan();
    } else {
      setState({ connectionMode: 'gatt', deviceKind: monitorKind });
    }

    setState({
      message: deviceIsS400
        ? 'Perangkat S400 terhubung. Menunggu paket terenkripsi dan proses decode berat.'
        : monitorKind === 'smartgrowth'
          ? 'SmartGrowth terhubung. Pembacaan tinggi dan berat via BLE aktif.'
          : monitorKind === 'standard'
            ? 'Perangkat BLT berhasil terhubung. Pembacaan berat via BLE aktif.'
            : 'Perangkat BLT berhasil terhubung, tapi layanan timbangan (GATT Weight Scale) tidak terdeteksi.',
    });
    return true;
  } catch (error) {
    if (!isS400) {
      await releaseFailedConnection(deviceId);
      if (!lastAttempt) {
        return 'retry';
      }
    }
    if (options.auto) {
      if (__DEV__) {
        console.log('[autoReconnect] connect failed', error instanceof Error ? error.message : error);
      }
    } else {
      setState({
        message: error instanceof Error ? error.message : 'Gagal menghubungkan perangkat.',
      });
    }
    return false;
  } finally {
    setState({ isScanning: false, busyAction: null, busyDeviceId: null });
    const disabledId = pendingDisabledDeviceId;
    pendingDisabledDeviceId = null;
    if (disabledId) {
      handleDeviceDisabled(disabledId);
    }
  }
}

export type DisconnectOptions = {
  message?: string;
  /** 'user' (default) pauses auto-reconnect for this device until a manual connect. */
  reason?: 'user' | 'disabled';
};

export async function disconnectDevice(deviceId: string, options: DisconnectOptions = {}) {
  const { message: doneMessage, reason = 'user' } = options;
  if (reason === 'user') {
    pauseAutoReconnectFor(deviceId);
  }
  setState({ busyAction: 'disconnect', busyDeviceId: deviceId, message: null });

  try {
    stopTrackingDevice(deviceId);
    disconnectSubscription?.remove();
    disconnectSubscription = null;
    stopMonitoringWeightScale(deviceId);
    if (activeScan === 'listen') {
      await stopScan();
    }

    const manager = getBleManager();
    const isGattConnected = manager
      ? await manager.isDeviceConnected(deviceId).catch(() => false)
      : false;
    if (manager && isGattConnected) {
      await manager.cancelDeviceConnection(deviceId);
    }

    setConnectedBleDevice(null);
    markConnected(null);
    setState({
      connectionMode: null,
      deviceKind: null,
      message: doneMessage ?? 'Perangkat BLT berhasil diputuskan.',
    });
  } catch (error) {
    setState({
      message: error instanceof Error ? error.message : 'Gagal memutuskan perangkat.',
    });
  } finally {
    setState({ busyAction: null, busyDeviceId: null });
  }
}

function scanForDevice(target: { bleId: string; name: string | null }): Promise<string | null> {
  const manager = getBleManager();
  if (!manager) {
    return Promise.resolve(null);
  }
  // Names are only trusted when unique per unit (SmartGrowth-<serial>); a generic
  // scale name could match a nearby scale of the same model.
  const matchName = target.name && isSmartGrowthName(target.name) ? target.name : null;

  return new Promise(resolve => {
    let done = false;
    let timeout: ReturnType<typeof setTimeout> | null = null;
    const finish = (foundId: string | null) => {
      if (done) {
        return;
      }
      done = true;
      if (timeout) {
        clearTimeout(timeout);
      }
      stopScan().finally(() => resolve(foundId));
    };
    timeout = setTimeout(() => finish(null), RECONNECT_SCAN_DURATION_MS);
    try {
      Promise.resolve(
        manager.startDeviceScan(null, { scanMode: ScanMode.LowLatency }, (error, device) => {
          if (error) {
            finish(null);
            return;
          }
          if (
            device &&
            (device.id === target.bleId ||
              (matchName !== null && getBleDeviceName(device) === matchName))
          ) {
            finish(device.id);
          }
        }),
      ).catch(() => finish(null));
    } catch {
      finish(null);
    }
  });
}

/**
 * Background auto-reconnect attempt: direct connect by id, then a short
 * filtered scan. Quiet (no messages, no prompts); returns whether it connected.
 * Callers must have checked permissions and Bluetooth state already.
 */
export async function reconnectToDevice(target: { bleId: string; name: string | null }) {
  ensureInitialized();
  const isBlocked = () =>
    getDeviceSessionSnapshot().connectedDeviceId !== null ||
    state.busyDeviceId !== null ||
    state.isScanning;
  if (isBlocked()) {
    return false;
  }
  if (await connectDeviceInternal(target.bleId, { auto: true, name: target.name })) {
    return true;
  }
  if (isBlocked()) {
    return getDeviceSessionSnapshot().connectedDeviceId !== null;
  }

  // Hold the busy flag during the scan so manual scan/connect wait for it.
  setState({ busyAction: 'connect', busyDeviceId: target.bleId });
  let foundId: string | null = null;
  try {
    foundId = await scanForDevice(target);
  } finally {
    setState({ busyAction: null, busyDeviceId: null });
  }
  if (!foundId) {
    return false;
  }
  return connectDeviceInternal(foundId, { auto: true, name: target.name });
}

/**
 * Sends a Control command (tare / start / calibration) to a connected SmartGrowth
 * station. `params` are the command's parameter bytes (protocol section 6).
 */
export async function sendSmartGrowthControl(
  command: (typeof SMARTGROWTH_COMMANDS)[keyof typeof SMARTGROWTH_COMMANDS],
  params: number[] = [],
) {
  const { connectedDeviceId } = getDeviceSessionSnapshot();
  const manager = getBleManager();
  if (!connectedDeviceId || !manager || state.deviceKind !== 'smartgrowth') {
    return false;
  }
  try {
    await manager.writeCharacteristicWithResponseForDevice(
      connectedDeviceId,
      SMARTGROWTH_SERVICE_UUID,
      SMARTGROWTH_CONTROL_CHAR_UUID,
      encodeSmartGrowthCommand(command, params),
    );
    return true;
  } catch (error) {
    setState({
      message: error instanceof Error ? error.message : 'Perintah ke alat gagal dikirim.',
    });
    return false;
  }
}

export function getDeviceManagerState() {
  return state;
}

export function subscribeDeviceManager(listener: () => void) {
  ensureInitialized();
  stateListeners.add(listener);
  return () => {
    stateListeners.delete(listener);
  };
}

export function useDeviceManager() {
  return useSyncExternalStore(subscribeDeviceManager, getDeviceManagerState);
}
