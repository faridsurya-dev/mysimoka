import AsyncStorage from '@react-native-async-storage/async-storage';
import {
  getSensorHeightCm,
  isSensorHeightLoaded,
  parseSensorHeightCm,
  setSensorHeightCm,
} from './sensorHeight';

// Stored on this phone per BLE device id (Android: MAC address).
const STORAGE_PREFIX = '@mysimoka/sensor-height-cm/';

/** Loads a unit's stored sensor height into memory (no-op if already loaded). */
export async function loadSensorHeight(deviceId: string): Promise<number | null> {
  if (isSensorHeightLoaded(deviceId)) {
    return getSensorHeightCm(deviceId);
  }
  try {
    const stored = parseSensorHeightCm(await AsyncStorage.getItem(STORAGE_PREFIX + deviceId));
    setSensorHeightCm(deviceId, stored);
    return stored;
  } catch {
    // Not marked as loaded: the next connect tries again.
    return null;
  }
}

/** Validates and stores the sensor height. Returns false if the value is invalid. */
export async function saveSensorHeight(deviceId: string, rawValue: string): Promise<boolean> {
  const cm = parseSensorHeightCm(rawValue);
  if (cm === null) {
    return false;
  }
  await AsyncStorage.setItem(STORAGE_PREFIX + deviceId, String(cm));
  setSensorHeightCm(deviceId, cm);
  return true;
}
