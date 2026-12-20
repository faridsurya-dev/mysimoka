# Kalibrasi berat SG-14F13A

Diambil 2026-12-20, data mentah HX711 (`adc`, firmware 2.7.0), tanpa tiang. Disimpan ke alat dengan firmware 2.7.1.

`kg = 0,0000428547 * (adc - nol)`, sekitar 23.334,7 hitungan per kg, RMSE 0,076 kg.

| Acuan (kg) | adc - nol | Hasil regresi (kg) | Selisih (kg) |
|---|---|---|---|
| 9 | 207734 | 8,90 | -0,10 |
| 16,7 | 389805 | 16,70 | 0,00 |
| 31,5 | 735325 | 31,51 | +0,01 |
| 63,3 | 1479471 | 63,40 | +0,10 |
| 65,2 | 1519240 | 65,11 | -0,09 |

Memasukkan ulang tanpa beban (hapus dulu dengan `xw *`):

```
pw 9 207734
pw 16.7 389805
pw 31.5 735325
pw 63.3 1479471
pw 65.2 1519240
```

- Setelah tiang dipasang cukup tare. Kalibrasi ulang bila mekanik load cell diubah.
- Timbangan acuan belum dicatat. Berat acuan 9 kg perlu ditimbang ulang.
- Uji dengan beban di luar kalibrasi (tanpa tiang): 51,5 kg terbaca 51,58 kg, kisaran 51,52 sampai 51,62, 27 bacaan, satu kali naik.
- Belum diuji dengan tiang.
- Kalibrasi sebelumnya: `backup/kalibrasi-sebelum-2.7.0_2026-12-20.bin` (flash 0x8000 sampai 0xFFFF).
