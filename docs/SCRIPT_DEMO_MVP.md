# Script Video Demo MVP — Smart-Sanitation eSOS
**Kelompok 4 — Desain Proyek 2 FTUI** | **Target Durasi: ±4 Menit**

> **Aturan Main Presenter:** Bicara santai dan jelas. Ikuti urutan **[AKSI]** → **[UCAPKAN]** → **[TUNJUKKAN DI LAYAR]**.

---

## Persiapan 1 Menit (Sebelum Klik Rekam)
- [ ] Firmware **Gateway** sudah versi terbaru (Downlink aktif) & **Node WC** menyala.
- [ ] **Internet Laptop MATI** — hanya terhubung ke jaringan lokal CPE220 (`192.168.101.2`).
- [ ] Server jalan: `.\esos_server.exe` di `src/server`.
- [ ] Browser buka `http://localhost:8000` (`Ctrl + Shift + R`) → status **`WS: LIVE`** & **`OFFLINE INTRANET`**.

---

## Scene 1 — Pembukaan & Bukti 100% Offline *(30 detik)*
- **[AKSI]** Tunjukkan alat fisik sekilas (Aki + LCD SCC, Node WC, Gateway + CPE220), lalu arahkan ke layar Laptop (`localhost:8000`) dan tunjukkan ikon Wi-Fi *No Internet*.
- **[UCAPKAN]**
  > "Halo, kami dari Kelompok 4 FTUI mempersembahkan **Smart-Sanitation eSOS** — sistem monitoring dan kendali sanitasi darurat pascabencana yang bekerja **100% offline tanpa internet**. Seluruh data dikirim lewat **LoRa 433 MHz** ke Gateway, masuk ke **MQTT dan PostgreSQL lokal**, lalu tampil di Dashboard ini."
- **[TUNJUKKAN DI LAYAR]** Status pojok kanan atas: **`WS: LIVE`** dan **`OFFLINE INTRANET`**.

---

## Scene 2 — Telemetri Real-Time *(35 detik)*
- **[AKSI]** Tampilkan layar Dashboard selama 2–3 siklus paket (10–15 detik).
- **[UCAPKAN]**
  > "Bisa dilihat di layar, paket data dari Node WC masuk otomatis setiap 5 detik melalui LoRa, dicatat waktunya oleh **RTC DS3231 di Gateway**, lalu langsung memperbarui angka **Sequence Paket**, indikator kesegaran **`live`**, dan grafik tanpa perlu *refresh* halaman."
- **[TUNJUKKAN DI LAYAR]** `Seq #` bertambah otomatis, badge **`live · Xs ago`**, dan jam **Sinkronisasi Terakhir** berubah.

---

## Scene 3 — Uji Sensor Level Air Tangki *(40 detik)*
- **[AKSI]** Naikkan permukaan air di wadah tangki uji (`13,5 cm`) atau dekatkan papan reflektor ke sensor ultrasonik JSN-SR04T.
- **[UCAPKAN]**
  > "Pertama, kita uji sensor ultrasonik **JSN-SR04T** untuk ketinggian tangki septik setinggi 13,5 sentimeter. Saat permukaan air naik, persentase kapasitas dan grafik **Tren Ketinggian Tangki** langsung naik, dan indikator berubah menjadi peringatan saat mendekati penuh."
- **[TUNJUKKAN DI LAYAR]** Kartu **Ketinggian Tangki Septik** (`cm` & `%`), progress bar, dan grafik kanan.

---

## Scene 4 — Uji Sensor Gas Beracun NH₃ & H₂S *(40 detik)*
- **[AKSI]** Dekatkan sumber gas uji ringan ke sensor MQ-137 (NH₃) / MQ-136 (H₂S).
- **[UCAPKAN]**
  > "Selanjutnya, kita uji sensor gas **MQ-137 untuk Amonia** dan **MQ-136 untuk H₂S**. Begitu gas terdeteksi, konsentrasi dalam **ppm** langsung terbaca, status otomatis berubah dari *Normal* ke *Warning* atau *Critical*, dan tren kenaikannya terekam di grafik."
- **[TUNJUKKAN DI LAYAR]** Kartu **NH₃ / H₂S**, perubahan warna badge, dan grafik **Tren Gas Beracun**.

---

## Scene 5 — Uji Kontrol Kunci Pintu 2-Arah dari Dashboard *(55 detik)*
- **[AKSI]**
  1. Klik tombol **`Kunci Pintu (Posisi 90°)`** di Dashboard → tunggu maks ±5 detik → sorot **servo MG90S bergerak mengunci**.
  2. Klik tombol **`Buka Kunci (Posisi 0°)`** di Dashboard → tunggu maks ±5 detik → sorot **servo MG90S kembali membuka**.
- **[UCAPKAN]**
  > "Sistem ini juga mendukung kendali **2 arah** dari posko. Saat saya klik **Kunci Pintu**, server mengirim perintah lewat MQTT ke Gateway, lalu dipancarkan via LoRa ke Node WC — bisa dilihat, servo pintu langsung mengunci. Sekarang kita klik **Buka Kunci**, dan servo kembali terbuka."
- **[TUNJUKKAN DI LAYAR]** Notifikasi hijau **`Perintah Kunci Pintu (90°) terkirim ke Gateway`** + gerakan fisik servo.

---

## Scene 6 — Uji Darurat SOS & *Fail-Safe* *(40 detik)*
- **[AKSI]**
  1. Pastikan servo dalam kondisi **terkunci (`90°`)**.
  2. Tekan **Tombol Fisik SOS** di dalam bilik WC.
- **[UCAPKAN]**
  > "Untuk keselamatan pengguna agar tidak pernah terjebak di dalam bilik, kami siapkan **Tombol Darurat SOS**. Saat pintu terkunci lalu tombol SOS ditekan, dalam **kurang dari setengah detik** servo langsung membuka otomatis secara lokal tanpa menunggu server, dan di Dashboard posko langsung muncul **Banner Peringatan Darurat SOS**."
- **[TUNJUKKAN DI LAYAR]** Servo langsung terbuka ke `0°` + **Banner Merah SOS** muncul di atas Dashboard.

---

## Scene 7 — Tabel PostgreSQL, Filter & Ekspor CSV *(35 detik)*
- **[AKSI]**
  1. Klik menu sidebar **`Data Telemetri`**.
  2. Pilih filter **`Status SOS = SOS Aktif`**.
  3. Klik **`Detail`** pada 1 baris → tutup → klik **`Ekspor CSV`**.
- **[UCAPKAN]**
  > "Seluruh data telemetri tersimpan permanen di **PostgreSQL**. Petugas posko dapat memfilter data berdasarkan node, status, ambang sensor, maupun kejadian SOS, memeriksa detail forensik paket, dan mengekspor laporan ke **CSV** secara offline. Sekian demo **Smart-Sanitation eSOS** dari Kelompok 4 FTUI, terima kasih."
- **[TUNJUKKAN DI LAYAR]** Hasil filter tabel, modal detail UUIDv7, dan file `.csv` terunduh.
