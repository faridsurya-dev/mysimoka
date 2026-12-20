import type { SmartGrowthSensorStatus } from './smartGrowth';

/** null = unknown yet / not a SmartGrowth; 'unsupported' = old firmware without Status. */
export type DeviceSensorStatus = SmartGrowthSensorStatus | 'unsupported' | null;

export type DeviceReadingSource =
  | 'gatt_weight_scale'
  | 'gatt_body_composition'
  | 's400_advertisement'
  | 'smartgrowth';

export type DeviceSessionSnapshot = {
  connectedDeviceId: string | null;
  connectedDeviceName: string | null;
  /** Admin nickname from the school device registry (preferred display name). */
  connectedDeviceLabel: string | null;
  /** Notice that outlives the connection, e.g. the device was disabled by the school admin. */
  deviceNotice: string | null;
  /** Set while auto-reconnect is trying to reach the last device. */
  reconnectingDeviceName: string | null;
  /** Latest weight from the device (stable or not); see latestReadingStable. */
  latestWeightKg: number | null;
  latestWeightAt: string | null;
  /** Latest height (SmartGrowth station only). */
  latestHeightCm: number | null;
  latestHeightAt: string | null;
  /** Latest distance sensor -> head (SmartGrowth firmware >= 2.6). */
  latestDistanceCm: number | null;
  /** True when the latest reading is final (safe to auto-fill). */
  latestReadingStable: boolean;
  latestReadingAt: string | null;
  latestReadingSource: DeviceReadingSource | null;
  /** Raw frame of the latest reading as lowercase hex (for device_payload). */
  latestRawHex: string | null;
  latestSequence: number | null;
  latestBatteryPct: number | null;
  /** SmartGrowth sensor checklist (Status characteristic); cleared on disconnect. */
  sensorStatus: DeviceSensorStatus;
};

const EMPTY_READING = {
  latestWeightKg: null,
  latestWeightAt: null,
  latestHeightCm: null,
  latestHeightAt: null,
  latestDistanceCm: null,
  latestReadingStable: false,
  latestReadingAt: null,
  latestReadingSource: null,
  latestRawHex: null,
  latestSequence: null,
  latestBatteryPct: null,
  sensorStatus: null,
} as const;

let snapshot: DeviceSessionSnapshot = {
  connectedDeviceId: null,
  connectedDeviceName: null,
  connectedDeviceLabel: null,
  deviceNotice: null,
  reconnectingDeviceName: null,
  ...EMPTY_READING,
};

const listeners = new Set<() => void>();

export function getDeviceSessionSnapshot(): DeviceSessionSnapshot {
  return snapshot;
}

export function subscribeDeviceSession(listener: () => void) {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}

function emitChange() {
  for (const listener of listeners) {
    listener();
  }
}

export function setConnectedBleDevice(device: { id: string; name: string } | null) {
  snapshot = {
    ...snapshot,
    connectedDeviceId: device?.id ?? null,
    connectedDeviceName: device?.name ?? null,
    connectedDeviceLabel: null,
    // A new connection supersedes any notice about a previous device.
    deviceNotice: device ? null : snapshot.deviceNotice,
    reconnectingDeviceName: device ? null : snapshot.reconnectingDeviceName,
  };

  if (!device) {
    snapshot = { ...snapshot, ...EMPTY_READING };
  }

  emitChange();
}

/** Applies the registry label, only if that device is still the connected one. */
export function setConnectedDeviceLabel(deviceId: string, label: string | null) {
  if (snapshot.connectedDeviceId !== deviceId || snapshot.connectedDeviceLabel === label) {
    return;
  }
  snapshot = { ...snapshot, connectedDeviceLabel: label };
  emitChange();
}

export function setReconnectingDeviceName(name: string | null) {
  if (snapshot.reconnectingDeviceName === name) {
    return;
  }
  snapshot = { ...snapshot, reconnectingDeviceName: name };
  emitChange();
}

function isSameSensorStatus(a: DeviceSensorStatus, b: DeviceSensorStatus) {
  if (a === b) {
    return true;
  }
  if (!a || !b || a === 'unsupported' || b === 'unsupported') {
    return false;
  }
  return (Object.keys(a) as Array<keyof SmartGrowthSensorStatus>).every(key => a[key] === b[key]);
}

export function setSensorStatus(status: DeviceSensorStatus) {
  // Ignore late notifications after disconnect and identical periodic frames (every 5 s).
  if (!snapshot.connectedDeviceId || isSameSensorStatus(snapshot.sensorStatus, status)) {
    return;
  }
  snapshot = { ...snapshot, sensorStatus: status };
  emitChange();
}

export function setDeviceNotice(notice: string | null) {
  if (snapshot.deviceNotice === notice) {
    return;
  }
  snapshot = { ...snapshot, deviceNotice: notice };
  emitChange();
}

const SAME_READING_REFRESH_MS = 1000;

export type DeviceReading = {
  weightKg?: number | null;
  heightCm?: number | null;
  distanceCm?: number | null;
  stable: boolean;
  source: DeviceReadingSource;
  rawHex?: string | null;
  sequence?: number | null;
  batteryPct?: number | null;
};

export function setLatestReading(reading: DeviceReading) {
  const weightKg = reading.weightKg ?? null;
  const heightCm = reading.heightCm ?? null;
  const distanceCm = reading.distanceCm ?? null;
  // A SmartGrowth frame is the whole measurement: no height means it was not
  // measured, so the previous child's height must not be kept.
  const isWholeMeasurement = reading.source === 'smartgrowth';
  if (weightKg === null && heightCm === null) {
    return;
  }

  // Devices repeat identical frames; re-rendering every subscribed screen for
  // each one is wasteful, so identical readings refresh at most once a second.
  const previousAt = snapshot.latestReadingAt ? Date.parse(snapshot.latestReadingAt) : 0;
  const isSame =
    (weightKg === null || snapshot.latestWeightKg === weightKg) &&
    ((heightCm === null && !isWholeMeasurement) || snapshot.latestHeightCm === heightCm) &&
    snapshot.latestDistanceCm === distanceCm &&
    snapshot.latestReadingStable === reading.stable;
  if (isSame && Date.now() - previousAt < SAME_READING_REFRESH_MS) {
    return;
  }

  const now = new Date().toISOString();
  snapshot = {
    ...snapshot,
    latestWeightKg: weightKg ?? snapshot.latestWeightKg,
    latestWeightAt: weightKg !== null ? now : snapshot.latestWeightAt,
    latestHeightCm: isWholeMeasurement ? heightCm : heightCm ?? snapshot.latestHeightCm,
    latestHeightAt:
      heightCm !== null ? now : isWholeMeasurement ? null : snapshot.latestHeightAt,
    latestDistanceCm: distanceCm,
    latestReadingStable: reading.stable,
    latestReadingAt: now,
    latestReadingSource: reading.source,
    latestRawHex: reading.rawHex ?? null,
    latestSequence: reading.sequence ?? null,
    latestBatteryPct: reading.batteryPct ?? snapshot.latestBatteryPct,
  };
  emitChange();
}

/** Legacy helper: a final weight-only reading (standard scales, S400). */
export function setLatestWeightKg(
  weightKg: number,
  source: DeviceReadingSource = 'gatt_weight_scale',
  rawHex: string | null = null,
) {
  setLatestReading({ weightKg, stable: true, source, rawHex });
}
