# Inkubator Telur IoT (Dashboard + Wokwi ESP32)

Dashboard monitoring dan kendali inkubator telur berbasis web (`index.html`) yang terhubung ke simulasi **Wokwi ESP32** (`sketch.ino` + `diagram.json`) melalui **MQTT**.

## Arsitektur Koneksi

```text
[ESP32 di Wokwi (WiFi: Wokwi-GUEST)]
   │  MQTT TCP (broker.emqx.io:1883)
   ├── Publish ──▶  <TOPIC_ID>/telemetry  ──▶  [index.html via WSS :8084]
   ├── LWT     ──▶  <TOPIC_ID>/status     ──▶  (deteksi putus seketika)
   └── Sub     ◀──  <TOPIC_ID>/control    ◀──  [Tombol Kontrol di Web]
```

Default `TOPIC_ID`: `inkubator-telur-001` (ubah jika menggunakan broker publik bersama agar tidak bentrok dengan pengguna lain).

## Cara Menjalankan di Wokwi

1. Buka [wokwi.com](https://wokwi.com/) → buat project baru **ESP32**.
2. Salin isi file berikut ke project Wokwi:
   - `sketch.ino` → tab kode utama
   - `diagram.json` → tab `diagram.json`
   - `libraries.txt` → tab Library Manager / `libraries.txt`
3. Jalankan simulasi di Wokwi (tunggu Serial Monitor menampilkan `[MQTT] Terhubung!`).
4. Buka `index.html` di browser (atau klik sensor **DHT22** di Wokwi untuk menggeser slider suhu & kelembapan).
5. Jika ingin menguji dashboard tanpa Wokwi menyala, klik tombol **Mode Demo** di bagian atas `index.html`.

## Mapping Pin (`diagram.json` ↔ `sketch.ino`)

| Komponen | Pin ESP32 | Fungsi |
|---|---|---|
| Sensor DHT22 (`dht1`) | GPIO `23` | Baca suhu & kelembapan |
| Relay Lampu (`relay1`) + LED Kuning | GPIO `18` | Pemanas (Thermostat hysteresis + Manual) |
| LED Biru (`ledFan`) | GPIO `19` | Kipas exhaust otomatis saat overheat / Manual |
| Motor Servo (`servo1`) | GPIO `26` | Pemutar rak telur otomatis / manual |
| Buzzer (`bz1`) | GPIO `27` | Alarm overheat, terlalu dingin, atau sensor error |
| Pushbutton Hijau (`btnTurn`) | GPIO `14` | Putar telur manual / bisukan alarm |
