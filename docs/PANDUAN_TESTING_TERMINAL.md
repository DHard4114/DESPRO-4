# Panduan Menyalakan & Testing Sistem Smart-Sanitation eSOS via Terminal

**Alur Sistem:**
`Node WC / Mockup` → `MQTT Mosquitto (:1883)` → `Server Go ETL/API/Dashboard (:8000)` → `PostgreSQL (:5432)`

---

## 1. Database (PostgreSQL 17 — Port `5432`)

**Cek status service PostgreSQL:**
```powershell
Get-Service postgresql-x64-17
```

**Nyalakan jika berstatus `Stopped`** *(jalankan PowerShell sebagai Administrator)*:
```powershell
Start-Service postgresql-x64-17
```

**Cek port `5432` sudah aktif:**
```powershell
Get-NetTCPConnection -LocalPort 5432 -ErrorAction SilentlyContinue
```

**Cek daftar tabel di database `esos_db`:**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -d esos_db -c "\dt"
```

**(Khusus laptop baru / DB masih kosong) Buat DB & jalankan schema:**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -c "CREATE DATABASE esos_db;"
psql -U postgres -h localhost -d esos_db -f "c:\Users\dapah\Documents\DESPRO\DESPRO2_SMART_SANITATION_MODULAR\src\server\database\postgres_schema.sql"
```

---

## 2. MQTT Broker (Mosquitto — Port `1883`)

**Cek status service Mosquitto:**
```powershell
Get-Service mosquitto
```

**Nyalakan jika berstatus `Stopped`** *(jalankan PowerShell sebagai Administrator)*:
```powershell
Start-Service mosquitto
```

**Cek port `1883` sudah aktif:**
```powershell
Get-NetTCPConnection -LocalPort 1883 -ErrorAction SilentlyContinue
```

**Buka Firewall Windows port `1883`** *(khusus uji dari ESP32 / perangkat lain via LAN/WiFi, jalankan sebagai Administrator)*:
```powershell
New-NetFirewallRule -DisplayName "Mosquitto MQTT 1883" -Direction Inbound -Protocol TCP -LocalPort 1883 -Action Allow
```

**Cek IP Ethernet/Wi-Fi laptop & ping router CPE220:**
```powershell
Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.InterfaceAlias -match "Ethernet|Wi-Fi" } | Select-Object InterfaceAlias, IPAddress
```
```powershell
ping 192.168.101.1
```

---

## 3. Backend Server Go (REST API + ETL + WebSocket + Dashboard)

> **Wajib** masuk ke folder `src\server` agar folder `./static` milik Dashboard terbaca.

**Jalankan di PowerShell Terminal 1:**
```powershell
cd c:\Users\dapah\Documents\DESPRO\DESPRO2_SMART_SANITATION_MODULAR\src\server
go run main.go
```

**Buka Web Dashboard di browser:**
```powershell
Start-Process "http://localhost:8000"
```

---

## 4. Testing MQTT dengan Mockup (Tanpa ESP32)

**Masuk ke folder proyek (PowerShell Terminal 2):**
```powershell
cd c:\Users\dapah\Documents\DESPRO\DESPRO2_SMART_SANITATION_MODULAR
```

**A. Self-Test Loopback 4 Skenario (Status, Telemetri, SOS, Command Servo):**
```powershell
python src/scripts/mqtt_mockup_test.py --host 127.0.0.1 --port 1883
```

**B. Simulator Kirim Data Kontinyu tiap 2 detik (masuk ke Dashboard & Database):**
```powershell
python src/scripts/mqtt_mockup_test.py --host 127.0.0.1 --port 1883 --mode pub --interval 2
```

**C. Simulator Kontinyu via IP LAN CPE220 (`192.168.101.2`):**
```powershell
python src/scripts/mqtt_mockup_test.py --host 192.168.101.2 --port 1883 --mode pub --interval 2
```

**D. Alternatif Simulator versi Go (`dummy_gateway.exe`):**
```powershell
cd c:\Users\dapah\Documents\DESPRO\DESPRO2_SMART_SANITATION_MODULAR\src\scripts
.\dummy_gateway.exe
```

**E. Monitor / Sniffer Live Semua Pesan MQTT (`esos/#`):**
```powershell
cd c:\Users\dapah\Documents\DESPRO\DESPRO2_SMART_SANITATION_MODULAR
python src/scripts/mqtt_mockup_test.py --host 127.0.0.1 --port 1883 --mode sub
```

**F. Uji Kirim Perintah Downlink Servo (`1`=LOCK, `2`=UNLOCK, `3`=FLUSH, `4`=ANGLE):**
```powershell
python src/scripts/mqtt_mockup_test.py --host 127.0.0.1 --port 1883 --mode cmd --cmd-id 1 --param 90
```

---

## 5. Buka MQTT Explorer (Opsional)

```powershell
Start-Process "$env:LOCALAPPDATA\Programs\MQTT-Explorer\MQTT Explorer.exe"
```

Pengaturan di MQTT Explorer:
- **Protocol:** `mqtt://`
- **Host:** `127.0.0.1` *(atau `192.168.101.2` saat tersambung LAN CPE220)*
- **Port:** `1883`
- **TLS / Validate Certificate:** `OFF`
- **Username / Password:** Kosongkan *(atau `esos_gateway` / `gateway_secret`)*

---

## 6. Verifikasi REST API & Query Database PostgreSQL

**A. Uji REST API (ambil data terbaru `WC_01`):**
```powershell
Invoke-RestMethod "http://localhost:8000/api/v1/nodes/WC_01/telemetry/latest" | ConvertTo-Json
```

**B. Lihat 5 baris data terbaru yang masuk ke tabel `telemetry_records`:**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -d esos_db -c "SELECT node_code, sequence_no, water_level_cm, ammonia_ppm, h2s_ppm, battery_voltage, sos_triggered, received_at FROM telemetry_records ORDER BY received_at DESC LIMIT 5;"
```

**C. Cek total jumlah data tersimpan (cek apakah terus bertambah):**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -d esos_db -c "SELECT COUNT(*) AS total_data FROM telemetry_records;"
```

**D. Cek daftar node terdaftar & ambang batas alarm (*threshold*):**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -d esos_db -c "SELECT node_code, node_label, is_active FROM sanitation_nodes;"
psql -U postgres -h localhost -d esos_db -c "SELECT metric_name, warning_value, critical_value, unit FROM node_threshold_configs;"
```

**E. Masuk ke konsol interaktif `psql` (jika ingin mengetik query SQL langsung):**
```powershell
$env:PGPASSWORD="postgres"
psql -U postgres -h localhost -d esos_db
```
Query SQL cepat di dalam `psql`:
```sql
SELECT node_code, sequence_no, water_level_cm, ammonia_ppm, h2s_ppm, battery_voltage, sos_triggered, received_at
FROM telemetry_records
ORDER BY received_at DESC
LIMIT 10;
```
```sql
SELECT COUNT(*) AS total_data FROM telemetry_records;
```

---

## 7. Testing Hardware Fisik (ESP32 Gateway + Node WC + CPE220)

**Cek port COM ESP32 yang terdeteksi di Windows:**
```powershell
[System.IO.Ports.SerialPort]::GetPortNames()
```

Urutan penyalaan:
1. Nyalakan **CPE220** & colok kabel LAN ke laptop.
2. Samakan IP Ethernet laptop dengan `MQTT_SERVER` di `src\firmware\gateway\include\config.h`.
3. Pastikan **PostgreSQL** & **Mosquitto** berstatus `Running`, serta **Firewall port `1883`** sudah diizinkan.
4. Jalankan **Server Go** (`go run main.go`) & buka `http://localhost:8000`.
5. Nyalakan **ESP32 Gateway**, lalu nyalakan **ESP32 Node WC**.

---

## 8. Menghentikan Testing

- Hentikan Server Go & Mockup: tekan **`Ctrl + C`** di masing-masing terminal PowerShell.
- *(Opsional)* Matikan service Mosquitto & PostgreSQL *(PowerShell Administrator)*:
```powershell
Stop-Service mosquitto
Stop-Service postgresql-x64-17
```
