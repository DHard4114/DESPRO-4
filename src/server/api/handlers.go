package api

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"strconv"
	"strings"
	"time"

	paho "github.com/eclipse/paho.mqtt.golang"
	"github.com/google/uuid"
	"github.com/gorilla/mux"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

// API struct menampung dependensi koneksi DB dan MQTT Broker
type API struct {
	DBPool     *pgxpool.Pool
	MQTTClient paho.Client
}

// ErrorEnvelope adalah standar error response REST API [ADR-05]
type ErrorEnvelope struct {
	Status string `json:"status"` // Selalu "error"
	Error  struct {
		Code    string `json:"code"`
		Message string `json:"message"`
		TraceID string `json:"trace_id"`
	} `json:"error"`
}

// respondError memformat response error menjadi Error Envelope
func respondError(w http.ResponseWriter, statusCode int, code, message string) {
	traceID, _ := uuid.NewV7() // Menggunakan UUIDv7 untuk TraceID
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(statusCode)
	json.NewEncoder(w).Encode(ErrorEnvelope{
		Status: "error",
		Error: struct {
			Code    string `json:"code"`
			Message string `json:"message"`
			TraceID string `json:"trace_id"`
		}{
			Code:    code,
			Message: message,
			TraceID: traceID.String(),
		},
	})
}

// GetLatestTelemetry godoc
// @Summary Ambil telemetri terbaru
// @Description Mengambil satu rekor data telemetri terbaru berdasarkan node_code
// @Tags Telemetry
// @Produce json
// @Param node_code path string true "Kode Node WC (misal: WC_01)"
// @Success 200 {object} map[string]interface{}
// @Failure 404 {object} ErrorEnvelope
// @Failure 500 {object} ErrorEnvelope
// @Router /api/v1/nodes/{node_code}/telemetry/latest [get]
func (api *API) GetLatestTelemetry(w http.ResponseWriter, r *http.Request) {
	vars := mux.Vars(r)
	nodeCode := vars["node_code"]

	ctx, cancel := context.WithTimeout(r.Context(), 5*time.Second)
	defer cancel()

	// Query data terakhir menggunakan node_code
	// Bergantung pada join atau subquery, di sini kita gunakan node_code
	// secara langsung yang ada di tabel telemetry_records (sesuai ERD Fase 0).
	query := `
		SELECT sequence_no, water_level_cm, ammonia_ppm, h2s_ppm, battery_voltage, sos_triggered, received_at
		FROM telemetry_records
		WHERE node_code = $1
		ORDER BY received_at DESC
		LIMIT 1
	`

	var rec struct {
		SequenceNo     uint32    `json:"sequence_no"`
		WaterLevelCM   float32   `json:"water_level_cm"`
		AmmoniaPPM     float32   `json:"ammonia_ppm"`
		H2SPPM         float32   `json:"h2s_ppm"`
		BatteryVoltage float32   `json:"battery_voltage"`
		SOSTriggered   bool      `json:"sos_triggered"`
		ReceivedAt     time.Time `json:"received_at"`
	}

	err := api.DBPool.QueryRow(ctx, query, nodeCode).Scan(
		&rec.SequenceNo, &rec.WaterLevelCM, &rec.AmmoniaPPM,
		&rec.H2SPPM, &rec.BatteryVoltage, &rec.SOSTriggered, &rec.ReceivedAt,
	)

	if err != nil {
		if err == pgx.ErrNoRows {
			respondError(w, http.StatusNotFound, "NOT_FOUND", "Data telemetri tidak ditemukan untuk node_code tersebut.")
			return
		}
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal mengeksekusi query database.")
		return
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	json.NewEncoder(w).Encode(map[string]interface{}{
		"status": "success",
		"data":   rec,
	})
}

// ActuationCommandPayload mendefinisikan JSON request body untuk perintah servo
type ActuationCommandPayload struct {
	NodeCode       string `json:"node_code"`
	CommandType    string `json:"command_type"` // OPEN_VALVE, CLOSE_VALVE, FLUSH_TANK (atau alias LOCK_DOOR, UNLOCK_DOOR, FLUSH, DIRECT_ANGLE)
	TargetAngleDeg int    `json:"target_angle_deg"`
	DirectAngle    bool   `json:"direct_angle,omitempty"`
}

// PostActuatorCommand godoc
// @Summary Kirim perintah aktuator (Servo)
// @Description Endpoint menerima perintah aktuator untuk node tertentu, menyimpannya ke PostgreSQL, dan mem-publish perintah downlink ke broker MQTT menuju Gateway.
// @Tags Actuator
// @Accept json
// @Produce json
// @Param Idempotency-Key header string true "UUID Idempotency Key untuk mencegah eksekusi ganda"
// @Param payload body ActuationCommandPayload true "Detail Perintah"
// @Success 202 {object} map[string]interface{}
// @Failure 400 {object} ErrorEnvelope
// @Failure 409 {object} ErrorEnvelope
// @Failure 500 {object} ErrorEnvelope
// @Router /api/v1/actuator/commands [post]
func (api *API) PostActuatorCommand(w http.ResponseWriter, r *http.Request) {
	// Wajib mengecek header Idempotency-Key [ADR-05]
	idempotencyKeyStr := r.Header.Get("Idempotency-Key")
	if idempotencyKeyStr == "" {
		respondError(w, http.StatusBadRequest, "MISSING_HEADER", "Header Idempotency-Key (UUID) wajib disertakan.")
		return
	}

	idempotencyKey, err := uuid.Parse(idempotencyKeyStr)
	if err != nil {
		respondError(w, http.StatusBadRequest, "INVALID_UUID", "Idempotency-Key harus berformat UUID.")
		return
	}

	var payload ActuationCommandPayload
	if err := json.NewDecoder(r.Body).Decode(&payload); err != nil {
		respondError(w, http.StatusBadRequest, "INVALID_JSON", "Format JSON payload tidak valid.")
		return
	}

	payload.NodeCode = strings.TrimSpace(payload.NodeCode)
	if payload.NodeCode == "" {
		respondError(w, http.StatusBadRequest, "INVALID_NODE", "Field node_code wajib diisi.")
		return
	}

	if payload.TargetAngleDeg < 0 || payload.TargetAngleDeg > 180 {
		respondError(w, http.StatusBadRequest, "INVALID_ANGLE", "target_angle_deg harus berada di rentang 0..180 derajat.")
		return
	}

	// Pemetaan ke kontrak DB (OPEN_VALVE, CLOSE_VALVE, FLUSH_TANK) & kontrak biner Gateway/Node WC (CMD 1..4)
	var dbCmdType string
	var fwCmdID uint8
	fwParam := uint8(payload.TargetAngleDeg)

	switch strings.ToUpper(strings.TrimSpace(payload.CommandType)) {
	case "CLOSE_VALVE", "LOCK_DOOR":
		dbCmdType = "CLOSE_VALVE"
		fwCmdID = 1 // CMD_LOCK_DOOR
		if payload.TargetAngleDeg == 0 && !payload.DirectAngle {
			fwParam = 90
		}
	case "OPEN_VALVE", "UNLOCK_DOOR":
		dbCmdType = "OPEN_VALVE"
		fwCmdID = 2 // CMD_UNLOCK_DOOR
	case "FLUSH_TANK", "FLUSH":
		dbCmdType = "FLUSH_TANK"
		fwCmdID = 3 // CMD_FLUSH (buka, tahan 2.5s, tutup)
		if payload.TargetAngleDeg == 0 {
			fwParam = 90
		}
	case "DIRECT_ANGLE":
		if payload.TargetAngleDeg >= 45 {
			dbCmdType = "CLOSE_VALVE"
		} else {
			dbCmdType = "OPEN_VALVE"
		}
		fwCmdID = 4 // CMD_DIRECT_ANGLE
	default:
		respondError(w, http.StatusBadRequest, "INVALID_COMMAND_TYPE", "command_type tidak dikenal (gunakan CLOSE_VALVE, OPEN_VALVE, FLUSH_TANK, atau DIRECT_ANGLE).")
		return
	}

	if payload.DirectAngle {
		fwCmdID = 4 // CMD_DIRECT_ANGLE
		fwParam = uint8(payload.TargetAngleDeg)
	}

	ctx, cancel := context.WithTimeout(r.Context(), 5*time.Second)
	defer cancel()

	// Resolve node_code menjadi node_id untuk konsistensi Relational Integrity
	var nodeID uuid.UUID
	err = api.DBPool.QueryRow(ctx, "SELECT node_id FROM sanitation_nodes WHERE node_code = $1", payload.NodeCode).Scan(&nodeID)
	if err != nil {
		if err == pgx.ErrNoRows {
			respondError(w, http.StatusBadRequest, "NODE_NOT_FOUND", "Node code tidak ditemukan.")
			return
		}
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal memvalidasi node code.")
		return
	}

	// Insert ke tabel actuation_commands (Akan gagal jika Idempotency Key sama [ADR-05])
	insertQuery := `
		INSERT INTO actuation_commands (node_id, idempotency_key, command_type, status)
		VALUES ($1, $2, $3, 'PENDING')
		RETURNING command_id
	`
	var commandID uuid.UUID
	err = api.DBPool.QueryRow(ctx, insertQuery, nodeID, idempotencyKey, dbCmdType).Scan(&commandID)
	if err != nil {
		var pgErr *pgconn.PgError
		if errors.As(err, &pgErr) && pgErr.Code == "23505" {
			respondError(w, http.StatusConflict, "IDEMPOTENCY_CONFLICT", "Perintah dengan Idempotency-Key ini sudah pernah diproses.")
			return
		}
		log.Printf("[ACTUATOR DB ERROR] Gagal menyimpan perintah aktuator: %v", err)
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal menyimpan perintah aktuator ke PostgreSQL.")
		return
	}

	// Publish perintah downlink ke Broker MQTT agar diterima ESP32 Gateway (topik esos/+/+/command)
	mqttTopic := fmt.Sprintf("esos/gateway_01/%s/command", payload.NodeCode)
	mqttBody, _ := json.Marshal(map[string]interface{}{
		"node_code":  payload.NodeCode,
		"command_id": fwCmdID,
		"parameter":  fwParam,
	})

	actionLabel := "Buka Kunci"
	if fwCmdID == 1 {
		actionLabel = "Kunci Pintu"
	} else if fwCmdID == 3 {
		actionLabel = "Uji Siklus Servo"
	} else if fwCmdID == 4 {
		actionLabel = "Atur Sudut Servo"
	}

	mqttStatus := "PENDING"
	respMsg := fmt.Sprintf("Perintah %s (%d°) tersimpan di database, broker MQTT belum siap.", actionLabel, fwParam)

	if api.MQTTClient != nil && api.MQTTClient.IsConnected() {
		tok := api.MQTTClient.Publish(mqttTopic, 1, false, mqttBody)
		if tok.WaitTimeout(3*time.Second) && tok.Error() == nil {
			mqttStatus = "SENT"
			_, _ = api.DBPool.Exec(ctx, "UPDATE actuation_commands SET status = 'SENT' WHERE command_id = $1", commandID)
			respMsg = fmt.Sprintf("Perintah %s (%d°) terkirim ke Gateway — servo %s bergerak pada siklus berikutnya.", actionLabel, fwParam, payload.NodeCode)
			log.Printf("[ACTUATOR MQTT TX] Topic=%s | Payload=%s | CommandID=%s", mqttTopic, string(mqttBody), commandID.String())
		} else {
			log.Printf("[ACTUATOR MQTT ERROR] Gagal publish ke %s: %v", mqttTopic, tok.Error())
		}
	} else {
		log.Printf("[ACTUATOR MQTT WARN] Klien MQTT tidak terhubung; perintah %s hanya tersimpan PENDING di DB.", commandID.String())
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusAccepted) // HTTP 202 Accepted
	json.NewEncoder(w).Encode(map[string]interface{}{
		"status": "success",
		"data": map[string]interface{}{
			"command_id":    commandID.String(),
			"node_code":     payload.NodeCode,
			"db_command":    dbCmdType,
			"fw_command_id": fwCmdID,
			"parameter":     fwParam,
			"mqtt_topic":    mqttTopic,
			"mqtt_status":   mqttStatus,
			"message":       respMsg,
		},
	})
}

// TelemetryRow merepresentasikan satu baris rekaman telemetri dari PostgreSQL
type TelemetryRow struct {
	RecordID       string    `json:"record_id"`
	NodeCode       string    `json:"node_code"`
	SequenceNo     int       `json:"sequence_no"`
	WaterLevelCM   float64   `json:"water_level_cm"`
	AmmoniaPPM     float64   `json:"ammonia_ppm"`
	H2SPPM         float64   `json:"h2s_ppm"`
	BatteryVoltage float64   `json:"battery_voltage"`
	SOSTriggered   bool      `json:"sos_triggered"`
	ReceivedAt     time.Time `json:"received_at"`
}

// GetNodes mengembalikan daftar node sanitasi terdaftar beserta ringkasan rekaman terakhir
func (api *API) GetNodes(w http.ResponseWriter, r *http.Request) {
	ctx, cancel := context.WithTimeout(r.Context(), 5*time.Second)
	defer cancel()

	query := `
		SELECT n.node_code, n.node_label, n.is_active,
		       COUNT(t.record_id) AS total_records,
		       MAX(t.received_at) AS last_received_at
		FROM sanitation_nodes n
		LEFT JOIN telemetry_records t ON t.node_id = n.node_id
		GROUP BY n.node_id, n.node_code, n.node_label, n.is_active
		ORDER BY n.node_code ASC
	`

	rows, err := api.DBPool.Query(ctx, query)
	if err != nil {
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal mengambil daftar node sanitasi.")
		return
	}
	defer rows.Close()

	type NodeSummary struct {
		NodeCode       string     `json:"node_code"`
		NodeLabel      string     `json:"node_label"`
		IsActive       bool       `json:"is_active"`
		TotalRecords   int64      `json:"total_records"`
		LastReceivedAt *time.Time `json:"last_received_at"`
	}

	nodes := make([]NodeSummary, 0)
	for rows.Next() {
		var n NodeSummary
		if err := rows.Scan(&n.NodeCode, &n.NodeLabel, &n.IsActive, &n.TotalRecords, &n.LastReceivedAt); err != nil {
			respondError(w, http.StatusInternalServerError, "DB_SCAN_ERROR", "Gagal membaca data node.")
			return
		}
		nodes = append(nodes, n)
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	json.NewEncoder(w).Encode(map[string]interface{}{
		"status": "success",
		"data":   nodes,
	})
}

// GetTelemetryHistory mengembalikan N data terakhir secara kronologis untuk grafik dashboard
func (api *API) GetTelemetryHistory(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	nodeCode := strings.TrimSpace(q.Get("node_code"))
	if nodeCode == "" {
		nodeCode = "WC_01"
	}
	limit := 30
	if v, err := strconv.Atoi(q.Get("limit")); err == nil && v > 0 && v <= 200 {
		limit = v
	}

	ctx, cancel := context.WithTimeout(r.Context(), 5*time.Second)
	defer cancel()

	query := `
		SELECT record_id::text, node_code, sequence_no,
		       COALESCE(water_level_cm, -1)::float8,
		       COALESCE(ammonia_ppm, -1)::float8,
		       COALESCE(h2s_ppm, -1)::float8,
		       COALESCE(battery_voltage, -1)::float8,
		       sos_triggered, received_at
		FROM (
			SELECT record_id, node_code, sequence_no, water_level_cm, ammonia_ppm, h2s_ppm, battery_voltage, sos_triggered, received_at
			FROM telemetry_records
			WHERE node_code = $1
			ORDER BY received_at DESC, sequence_no DESC
			LIMIT $2
		) sub
		ORDER BY received_at ASC, sequence_no ASC
	`

	rows, err := api.DBPool.Query(ctx, query, nodeCode, limit)
	if err != nil {
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal mengambil riwayat telemetri.")
		return
	}
	defer rows.Close()

	items := make([]TelemetryRow, 0, limit)
	for rows.Next() {
		var row TelemetryRow
		if err := rows.Scan(
			&row.RecordID, &row.NodeCode, &row.SequenceNo,
			&row.WaterLevelCM, &row.AmmoniaPPM, &row.H2SPPM,
			&row.BatteryVoltage, &row.SOSTriggered, &row.ReceivedAt,
		); err != nil {
			respondError(w, http.StatusInternalServerError, "DB_SCAN_ERROR", "Gagal membaca riwayat telemetri.")
			return
		}
		items = append(items, row)
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	json.NewEncoder(w).Encode(map[string]interface{}{
		"status": "success",
		"data":   items,
	})
}

// GetTelemetryRecords mengembalikan tabel telemetri PostgreSQL lengkap dengan filter kolom, sorting, dan paginasi
func (api *API) GetTelemetryRecords(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	ctx, cancel := context.WithTimeout(r.Context(), 8*time.Second)
	defer cancel()

	whereClauses := make([]string, 0)
	args := make([]interface{}, 0)
	argIdx := 1

	// 1. Filter Node
	if nodeCode := strings.TrimSpace(q.Get("node_code")); nodeCode != "" && !strings.EqualFold(nodeCode, "ALL") {
		whereClauses = append(whereClauses, fmt.Sprintf("node_code = $%d", argIdx))
		args = append(args, nodeCode)
		argIdx++
	}

	// 2. Filter SOS
	switch strings.ToLower(strings.TrimSpace(q.Get("sos"))) {
	case "true", "1":
		whereClauses = append(whereClauses, "sos_triggered = TRUE")
	case "false", "0":
		whereClauses = append(whereClauses, "sos_triggered = FALSE")
	}

	// 3. Filter Status Operasional (selaras ambang batas eSOS & tangki 13.5 cm)
	switch strings.ToLower(strings.TrimSpace(q.Get("status"))) {
	case "critical":
		whereClauses = append(whereClauses, "(sos_triggered = TRUE OR ammonia_ppm > 25 OR h2s_ppm > 5 OR water_level_cm >= 11)")
	case "warning":
		whereClauses = append(whereClauses, "(NOT (sos_triggered = TRUE OR ammonia_ppm > 25 OR h2s_ppm > 5 OR water_level_cm >= 11) AND (ammonia_ppm > 15 OR h2s_ppm > 2 OR water_level_cm >= 8))")
	case "nodata":
		whereClauses = append(whereClauses, "(water_level_cm < 0 AND ammonia_ppm < 0 AND h2s_ppm < 0)")
	case "normal":
		whereClauses = append(whereClauses, "(sos_triggered = FALSE AND NOT (water_level_cm < 0 AND ammonia_ppm < 0 AND h2s_ppm < 0) AND ammonia_ppm <= 15 AND h2s_ppm <= 2 AND water_level_cm < 8)")
	}

	// 4. Filter Rentang Waktu Preset / Custom
	switch strings.ToLower(strings.TrimSpace(q.Get("date_preset"))) {
	case "today":
		whereClauses = append(whereClauses, "received_at >= date_trunc('day', NOW() AT TIME ZONE 'Asia/Jakarta') AT TIME ZONE 'Asia/Jakarta'")
	case "7d":
		whereClauses = append(whereClauses, "received_at >= NOW() - INTERVAL '7 days'")
	case "30d":
		whereClauses = append(whereClauses, "received_at >= NOW() - INTERVAL '30 days'")
	}

	if fromStr := strings.TrimSpace(q.Get("from")); fromStr != "" {
		if t, err := time.Parse("2006-01-02", fromStr); err == nil {
			whereClauses = append(whereClauses, fmt.Sprintf("received_at >= $%d", argIdx))
			args = append(args, t)
			argIdx++
		}
	}
	if toStr := strings.TrimSpace(q.Get("to")); toStr != "" {
		if t, err := time.Parse("2006-01-02", toStr); err == nil {
			whereClauses = append(whereClauses, fmt.Sprintf("received_at < $%d", argIdx))
			args = append(args, t.Add(24*time.Hour))
			argIdx++
		}
	}

	// 5. Pencarian Teks (sequence_no / node_code)
	if search := strings.TrimSpace(q.Get("search")); search != "" {
		likeVal := "%" + search + "%"
		whereClauses = append(whereClauses, fmt.Sprintf("(node_code ILIKE $%d OR CAST(sequence_no AS TEXT) ILIKE $%d)", argIdx, argIdx))
		args = append(args, likeVal)
		argIdx++
	}

	// 6. Filter Rentang Numerik per Kolom Sensor
	addFloatFilter := func(paramName, colExpr, op string) {
		if raw := strings.TrimSpace(q.Get(paramName)); raw != "" {
			if val, err := strconv.ParseFloat(raw, 64); err == nil {
				whereClauses = append(whereClauses, fmt.Sprintf("%s %s $%d", colExpr, op, argIdx))
				args = append(args, val)
				argIdx++
			}
		}
	}
	addFloatFilter("min_water", "water_level_cm", ">=")
	addFloatFilter("max_water", "water_level_cm", "<=")
	addFloatFilter("min_nh3", "ammonia_ppm", ">=")
	addFloatFilter("max_nh3", "ammonia_ppm", "<=")
	addFloatFilter("min_h2s", "h2s_ppm", ">=")
	addFloatFilter("max_h2s", "h2s_ppm", "<=")

	whereSQL := ""
	if len(whereClauses) > 0 {
		whereSQL = "WHERE " + strings.Join(whereClauses, " AND ")
	}

	// 7. Whitelist Sorting Kolom (Aman dari SQL Injection)
	sortColMap := map[string]string{
		"received_at":     "received_at",
		"sequence_no":     "sequence_no",
		"node_code":       "node_code",
		"water_level_cm":  "water_level_cm",
		"ammonia_ppm":     "ammonia_ppm",
		"h2s_ppm":         "h2s_ppm",
		"battery_voltage": "battery_voltage",
		"sos_triggered":   "sos_triggered",
	}
	sortCol := sortColMap[strings.ToLower(strings.TrimSpace(q.Get("sort_by")))]
	if sortCol == "" {
		sortCol = "received_at"
	}
	sortDir := "DESC"
	if strings.EqualFold(strings.TrimSpace(q.Get("sort_dir")), "asc") {
		sortDir = "ASC"
	}

	// 8. Paginasi
	page := 1
	if v, err := strconv.Atoi(q.Get("page")); err == nil && v > 0 {
		page = v
	}
	pageSize := 25
	if v, err := strconv.Atoi(q.Get("page_size")); err == nil && v > 0 && v <= 200 {
		pageSize = v
	}
	offset := (page - 1) * pageSize

	// Query Ringkasan & Total Baris
	summaryQuery := fmt.Sprintf(`
		SELECT COUNT(*)::bigint,
		       COUNT(*) FILTER (WHERE sos_triggered = TRUE)::bigint,
		       COALESCE(MAX(water_level_cm) FILTER (WHERE water_level_cm >= 0), -1)::float8,
		       COALESCE(MAX(ammonia_ppm) FILTER (WHERE ammonia_ppm >= 0), -1)::float8,
		       COALESCE(MAX(h2s_ppm) FILTER (WHERE h2s_ppm >= 0), -1)::float8
		FROM telemetry_records
		%s
	`, whereSQL)

	var totalCount, sosCount int64
	var maxWater, maxNH3, maxH2S float64
	if err := api.DBPool.QueryRow(ctx, summaryQuery, args...).Scan(&totalCount, &sosCount, &maxWater, &maxNH3, &maxH2S); err != nil {
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal menghitung ringkasan telemetri.")
		return
	}

	// Query Data Halaman Aktif
	dataQuery := fmt.Sprintf(`
		SELECT record_id::text, node_code, sequence_no,
		       COALESCE(water_level_cm, -1)::float8,
		       COALESCE(ammonia_ppm, -1)::float8,
		       COALESCE(h2s_ppm, -1)::float8,
		       COALESCE(battery_voltage, -1)::float8,
		       sos_triggered, received_at
		FROM telemetry_records
		%s
		ORDER BY %s %s, sequence_no DESC
		LIMIT $%d OFFSET $%d
	`, whereSQL, sortCol, sortDir, argIdx, argIdx+1)

	dataArgs := append(append([]interface{}{}, args...), pageSize, offset)
	rows, err := api.DBPool.Query(ctx, dataQuery, dataArgs...)
	if err != nil {
		respondError(w, http.StatusInternalServerError, "DB_ERROR", "Gagal mengambil rekaman telemetri.")
		return
	}
	defer rows.Close()

	items := make([]TelemetryRow, 0, pageSize)
	for rows.Next() {
		var row TelemetryRow
		if err := rows.Scan(
			&row.RecordID, &row.NodeCode, &row.SequenceNo,
			&row.WaterLevelCM, &row.AmmoniaPPM, &row.H2SPPM,
			&row.BatteryVoltage, &row.SOSTriggered, &row.ReceivedAt,
		); err != nil {
			respondError(w, http.StatusInternalServerError, "DB_SCAN_ERROR", "Gagal membaca rekaman telemetri.")
			return
		}
		items = append(items, row)
	}

	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusOK)
	json.NewEncoder(w).Encode(map[string]interface{}{
		"status": "success",
		"data": map[string]interface{}{
			"items":     items,
			"total":     totalCount,
			"page":      page,
			"page_size": pageSize,
			"summary": map[string]interface{}{
				"total_records": totalCount,
				"sos_count":     sosCount,
				"max_water_cm":  maxWater,
				"max_nh3_ppm":   maxNH3,
				"max_h2s_ppm":   maxH2S,
			},
		},
	})
}
