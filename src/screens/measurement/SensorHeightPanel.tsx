import React, { useEffect, useState } from 'react';
import { StyleSheet, Text, View } from 'react-native';
import {
  SENSOR_HEIGHT_RANGE_CM,
  loadSensorHeight,
  parseSensorHeightCm,
  saveSensorHeight,
  useSensorHeightCm,
} from '../../features/device';
import { InlineAlert, PrimaryButton, TextField } from '../../shared/components';
import { colors, radius, spacing, typography } from '../../theme';

type SensorHeightPanelProps = {
  deviceId: string;
  /** Latest distance reported by the unit, shown so the operator can check it. */
  distanceCm: number | null;
};

const formatCm = (cm: number) => cm.toFixed(1).replace('.', ',');

/** Sensor height of a SmartGrowth unit: body height = sensor height - distance. */
export function SensorHeightPanel({ deviceId, distanceCm }: SensorHeightPanelProps) {
  const sensorHeightCm = useSensorHeightCm(deviceId);
  const [isEditing, setIsEditing] = useState(false);
  const [draft, setDraft] = useState('');
  const [error, setError] = useState<string | null>(null);
  const [isSaving, setIsSaving] = useState(false);

  useEffect(() => {
    loadSensorHeight(deviceId).catch(() => undefined);
  }, [deviceId]);

  const handleSave = async () => {
    if (parseSensorHeightCm(draft) === null) {
      setError(
        `Isi angka ${SENSOR_HEIGHT_RANGE_CM.min}–${SENSOR_HEIGHT_RANGE_CM.max} cm, contoh 200 atau 198,5.`,
      );
      return;
    }
    setIsSaving(true);
    setError(null);
    try {
      await saveSensorHeight(deviceId, draft);
      setIsEditing(false);
    } catch {
      setError('Tinggi sensor gagal disimpan. Coba lagi.');
    } finally {
      setIsSaving(false);
    }
  };

  return (
    <View style={styles.panel}>
      <Text style={styles.title}>Tinggi sensor</Text>
      <Text style={styles.text}>
        {sensorHeightCm !== null ? `${formatCm(sensorHeightCm)} cm` : 'Belum diisi'}
        {distanceCm !== null ? ` • jarak terbaca ${formatCm(distanceCm)} cm` : ''}
      </Text>
      {sensorHeightCm === null && !isEditing ? (
        <InlineAlert
          message="Isi tinggi sensor supaya tinggi badan bisa dihitung otomatis. Berat tetap terbaca."
          tone="warning"
        />
      ) : null}
      {isEditing ? (
        <>
          <TextField
            error={error}
            helperText="Ukur dengan meteran dari permukaan pijakan sampai muka sensor. Jika memakai papan kepala, kurangi dengan tebal papan. Ukur ulang bila sensor digeser."
            keyboardType="decimal-pad"
            label="Tinggi sensor (cm)"
            maxLength={6}
            onChangeText={value => {
              setDraft(value);
              setError(null);
            }}
            placeholder="contoh: 200"
            value={draft}
          />
          <View style={styles.actions}>
            <PrimaryButton
              disabled={isSaving || draft.trim().length === 0}
              label="Simpan"
              loading={isSaving}
              onPress={() => {
                handleSave().catch(() => undefined);
              }}
              size="sm"
            />
            <PrimaryButton
              disabled={isSaving}
              label="Batal"
              onPress={() => {
                setIsEditing(false);
                setError(null);
              }}
              size="sm"
              variant="ghost"
            />
          </View>
        </>
      ) : (
        <View style={styles.actions}>
          <PrimaryButton
            label={sensorHeightCm !== null ? 'Ubah' : 'Isi tinggi sensor'}
            onPress={() => {
              setDraft(sensorHeightCm !== null ? formatCm(sensorHeightCm) : '');
              setError(null);
              setIsEditing(true);
            }}
            size="sm"
            variant="outline"
          />
        </View>
      )}
    </View>
  );
}

const styles = StyleSheet.create({
  panel: {
    gap: spacing[8],
    borderRadius: radius.md,
    borderWidth: 1,
    borderColor: colors.border.subtle,
    backgroundColor: colors.surface.brandSubtle,
    padding: spacing[12],
  },
  title: {
    ...typography.labelMd,
    color: colors.text.primary,
  },
  text: {
    ...typography.bodySm,
    color: colors.text.secondary,
  },
  actions: {
    flexDirection: 'row',
    flexWrap: 'wrap',
    gap: spacing[8],
  },
});
