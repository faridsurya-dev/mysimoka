# Kalibrasi jarak SG-14F13A

Diambil 2026-12-19, firmware 2.6.0, sensor Sharp GP2Y0A02, papan dilapisi kertas HVS putih.

| Jarak asli (cm) | Nilai mentah (cm) |
|---|---|
| 30 | 25,0 |
| 50 | 40,5 |
| 70 | 56,3 |
| 90 | 72,5 |
| 110 | 88,7 |

Memasukkan ulang tanpa mengukur (hapus dulu dengan `xd *`):

```
pd 30 25.0
pd 50 40.5
pd 70 56.3
pd 90 72.5
pd 110 88.7
```

- Hanya berlaku untuk alat dan permukaan papan ini. Tanpa kertas, jarak 50 cm terbaca 32,1 mentah, bukan 40,5.

## Uji di jarak yang tidak dipakai kalibrasi

| Jarak asli (cm) | Alat, nilai tengah (cm) | Selisih (cm) | Kisaran (cm) |
|---|---|---|---|
| 60 | 59,2 | -0,8 | 57,7 sampai 61,2 |
| 100 | 102,2 | +2,2 | 99,0 sampai 105,9 |

Masing-masing satu kali penempatan papan, 20 bacaan.
