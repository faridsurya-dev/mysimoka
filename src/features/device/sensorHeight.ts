import { useSyncExternalStore } from 'react';

// Sensor height per SmartGrowth unit. Firmware >= 2.6 sends the distance from
// the sensor down to the head (board) instead of a body height, so the app
// computes: height = sensor height - distance. No storage import here, so the
// frame decoder stays unit-testable; see sensorHeightStore.ts for persistence.

/** Height of the sensor above the platform surface, in cm. */
export const SENSOR_HEIGHT_RANGE_CM = { min: 100, max: 260 } as const;

/** deviceId -> cm (null = known to be not set). */
type SensorHeightState = Record<string, number | null>;

let state: SensorHeightState = {};
const listeners = new Set<() => void>();

export function setSensorHeightCm(deviceId: string, cm: number | null) {
  state = { ...state, [deviceId]: cm };
  for (const listener of listeners) {
    listener();
  }
}

export function getSensorHeightCm(deviceId: string): number | null {
  return state[deviceId] ?? null;
}

export function isSensorHeightLoaded(deviceId: string) {
  return deviceId in state;
}

function subscribe(listener: () => void) {
  listeners.add(listener);
  return () => {
    listeners.delete(listener);
  };
}

export function useSensorHeightCm(deviceId: string | null) {
  return useSyncExternalStore(subscribe, () => (deviceId ? getSensorHeightCm(deviceId) : null));
}

/** "198,5" / "198.5" -> 198.5; null when not a number or outside the range. */
export function parseSensorHeightCm(value: string | null | undefined): number | null {
  const text = (value ?? '').trim().replace(',', '.');
  if (!/^\d+(\.\d+)?$/.test(text)) {
    return null;
  }
  const cm = Math.round(Number(text) * 10) / 10;
  return cm >= SENSOR_HEIGHT_RANGE_CM.min && cm <= SENSOR_HEIGHT_RANGE_CM.max ? cm : null;
}

export function heightFromDistance(sensorHeightCm: number | null, distanceCm: number | null) {
  if (sensorHeightCm === null || distanceCm === null) {
    return null;
  }
  return Math.round((sensorHeightCm - distanceCm) * 10) / 10;
}
