import AsyncStorage from '@react-native-async-storage/async-storage';
import { base64ToBytes, hexToBytes } from '../src/features/device/bytes';
import { getDeviceSessionSnapshot, setLatestReading } from '../src/features/device/deviceSession';
import {
  getSensorHeightCm,
  heightFromDistance,
  isSensorHeightLoaded,
  parseSensorHeightCm,
  setSensorHeightCm,
} from '../src/features/device/sensorHeight';
import { loadSensorHeight, saveSensorHeight } from '../src/features/device/sensorHeightStore';
import {
  SMARTGROWTH_DEVICE_INFO_CHAR_UUID,
  SMARTGROWTH_SERVICE_UUID,
  parseSmartGrowthMeasurement,
  smartGrowthSendsDistance,
  startSmartGrowthMonitor,
  stopSmartGrowthMonitor,
  withHeightFromDistance,
} from '../src/features/device/smartGrowth';

const hexToBase64 = (hex: string) => Buffer.from(hex, 'hex').toString('base64');

describe('distance frames (firmware >= 2.6)', () => {
  test('distance after the sequence, no height', () => {
    // Captured from firmware 2.7.3: 32.86 kg, distance 60.0 cm, measuring.
    const m = parseSmartGrowthMeasurement(hexToBytes('11D60CFFFF00005802'));
    expect(m).toMatchObject({ weightKg: 32.86, heightCm: null, distanceCm: 60, stable: false });
  });

  test('distance comes after the battery byte', () => {
    const m = parseSmartGrowthMeasurement(hexToBytes('1DD60CFFFF0000575802'));
    expect(m).toMatchObject({ batteryPct: 87, distanceCm: 60, stable: true });
  });

  test('no distance flag, a missing value or a truncated frame gives null', () => {
    expect(parseSmartGrowthMeasurement(hexToBytes('05DA0CFFFF1400'))?.distanceCm).toBeNull();
    expect(parseSmartGrowthMeasurement(hexToBytes('11D60CFFFF0000FFFF'))?.distanceCm).toBeNull();
    expect(parseSmartGrowthMeasurement(hexToBytes('11D60CFFFF000058'))?.distanceCm).toBeNull();
  });
});

describe('height = sensor height - distance', () => {
  const frame = parseSmartGrowthMeasurement(hexToBytes('15D60CFFFF00005802'))!;

  test('computes the height', () => {
    expect(heightFromDistance(198.5, 53.2)).toBe(145.3);
    expect(withHeightFromDistance(frame, 200).heightCm).toBe(140);
  });

  test('no sensor height: weight only', () => {
    expect(withHeightFromDistance(frame, null)).toMatchObject({ weightKg: 32.86, heightCm: null });
  });

  test('implausible height is rejected', () => {
    expect(withHeightFromDistance(frame, 100)).toMatchObject({ heightCm: null, heightOutOfRange: true });
  });

  test('a height sent by older firmware wins', () => {
    const old = parseSmartGrowthMeasurement(hexToBytes('0FEC09D204070057'))!;
    expect(withHeightFromDistance(old, 200).heightCm).toBe(123.4);
  });
});

test('firmware that sends a distance', () => {
  expect(['2.3.1', '2.5.0', '', null].map(smartGrowthSendsDistance)).toEqual([false, false, false, false]);
  expect(['2.6.0', '2.7.3', '2.10.0', '3.0.0'].map(smartGrowthSendsDistance)).toEqual([true, true, true, true]);
});

test('input accepts a comma and rejects bad values', () => {
  expect(parseSensorHeightCm(' 198,5 ')).toBe(198.5);
  expect(parseSensorHeightCm('200')).toBe(200);
  for (const bad of ['', 'abc', '2', '99', '261', '-200', '1,9,8', null]) {
    expect(parseSensorHeightCm(bad)).toBeNull();
  }
});

test('stored per device', async () => {
  expect(await saveSensorHeight('AA', '198,5')).toBe(true);
  expect(await saveSensorHeight('AA', '20')).toBe(false);
  expect(await loadSensorHeight('BB')).toBeNull();
  expect(getSensorHeightCm('AA')).toBe(198.5);
  expect(await AsyncStorage.getItem('@mysimoka/sensor-height-cm/AA')).toBe('198.5');
  await AsyncStorage.setItem('@mysimoka/sensor-height-cm/CC', '210');
  expect(isSensorHeightLoaded('CC')).toBe(false);
  expect(await loadSensorHeight('CC')).toBe(210);
});

test("the previous child's height is not kept when the distance is not read", () => {
  setLatestReading({ weightKg: 30, heightCm: 140, distanceCm: 60, stable: true, source: 'smartgrowth' });
  expect(getDeviceSessionSnapshot()).toMatchObject({ latestHeightCm: 140, latestDistanceCm: 60 });
  setLatestReading({ weightKg: 30, heightCm: null, stable: true, source: 'smartgrowth' });
  expect(getDeviceSessionSnapshot()).toMatchObject({
    latestWeightKg: 30,
    latestHeightCm: null,
    latestHeightAt: null,
    latestDistanceCm: null,
  });
});

test('BLE frame to session: height is filled from the stored sensor height', async () => {
  let notify: (error: unknown, c: { value: string } | null) => void = () => undefined;
  const device = {
    id: 'DD',
    services: async () => [{ uuid: SMARTGROWTH_SERVICE_UUID }],
    characteristicsForService: async () => [],
    readCharacteristicForService: async (_s: string, uuid: string) => ({
      value: uuid === SMARTGROWTH_DEVICE_INFO_CHAR_UUID ? hexToBase64('0102070353472D313446313341') : null,
    }),
    monitorCharacteristicForService: (_s: string, _c: string, listener: typeof notify) => {
      notify = listener;
      return { remove: () => undefined };
    },
  };
  setSensorHeightCm('DD', 200);
  expect(await startSmartGrowthMonitor(device as never)).toBe(true);
  const value = hexToBase64('15D60CFFFF09005802');
  expect(base64ToBytes(value)).toHaveLength(9);
  notify(null, { value });
  expect(getDeviceSessionSnapshot()).toMatchObject({
    latestWeightKg: 32.86,
    latestHeightCm: 140,
    latestDistanceCm: 60,
    latestReadingStable: true,
  });
  stopSmartGrowthMonitor('DD');
});
