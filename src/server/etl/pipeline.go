package etl

import (
	"context"
	"encoding/json"
	"log"
	"sync"
	"time"

	"smart-sanitation-esos/server/models"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

type dedupEntry struct {
	seq       uint32
	timestamp uint32
}

type Pipeline struct {
	InStream           chan models.RawMQTTMessage
	OutStream          chan models.TelemetryRecord
	DBPool             *pgxpool.Pool
	BroadcastTelemetry func(models.TelemetryRecord)

	// Cache untuk deduplikasi retry QoS 1 (node_code -> seq + timestamp terakhir)
	muDedup sync.RWMutex
	dedup   map[string]dedupEntry

	// Cache resolusi NodeCode ke NodeID
	muNodeID sync.RWMutex
	nodeIDs  map[string]string
}

func NewPipeline(dbPool *pgxpool.Pool) *Pipeline {
	return &Pipeline{
		InStream:  make(chan models.RawMQTTMessage, 1000), // Buffered channel [ADR-01]
		OutStream: make(chan models.TelemetryRecord, 1000),
		DBPool:    dbPool,
		dedup:     make(map[string]dedupEntry),
		nodeIDs:   make(map[string]string),
	}
}

// StartWorkers menjalankan pool Goroutine untuk mengolah JSON [ADR-01]
func (p *Pipeline) StartWorkers(workerCount int) {
	for i := 0; i < workerCount; i++ {
		go func(workerID int) {
			for msg := range p.InStream {
				var payload models.TelemetryPayload
				if err := json.Unmarshal(msg.Payload, &payload); err != nil {
					log.Printf("Worker %d: Gagal parse JSON dari topic %s: %v", workerID, msg.Topic, err)
					continue
				}

				// Deduplikasi QoS 1 yang aman terhadap reboot Node WC:
				// Hanya drop jika nomor sequence DAN timestamp identik (retry MQTT QoS 1).
				// Jika Node WC reboot dan mulai lagi dari Seq #1 dengan timestamp baru, TETAP DITERIMA!
				p.muDedup.RLock()
				lastEntry, exists := p.dedup[payload.NodeCode]
				p.muDedup.RUnlock()

				if exists && payload.SequenceNo == lastEntry.seq && payload.Timestamp == lastEntry.timestamp {
					continue
				}

				p.muDedup.Lock()
				p.dedup[payload.NodeCode] = dedupEntry{seq: payload.SequenceNo, timestamp: payload.Timestamp}
				p.muDedup.Unlock()

				// Resolusi NodeCode -> NodeID menggunakan Cache Internal
				p.muNodeID.RLock()
				nodeID, hasNodeID := p.nodeIDs[payload.NodeCode]
				p.muNodeID.RUnlock()

				if !hasNodeID {
					ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
					err := p.DBPool.QueryRow(ctx, "SELECT node_id FROM sanitation_nodes WHERE node_code = $1", payload.NodeCode).Scan(&nodeID)
					cancel()
					if err != nil {
						log.Printf("Worker %d: NodeCode %s tidak terdaftar di DB: %v", workerID, payload.NodeCode, err)
						continue // Drop pesan jika node tidak dikenal
					}
					p.muNodeID.Lock()
					p.nodeIDs[payload.NodeCode] = nodeID
					p.muNodeID.Unlock()
				}

				// Cek anomali (Threshold Cache) [ADR-07]
				// Di sini logika anomaly detection memicu Insert ke incident_alerts
				// ...

				receivedTime := time.Now()
				if payload.Timestamp > 0 {
					receivedTime = time.Unix(int64(payload.Timestamp), 0)
				}

				record := models.TelemetryRecord{
					NodeID:         nodeID,
					NodeCode:       payload.NodeCode,
					SequenceNo:     payload.SequenceNo,
					WaterLevelCM:   payload.WaterLevelCM,
					AmmoniaPPM:     payload.AmmoniaPPM,
					H2SPPM:         payload.H2SPPM,
					BatteryVoltage: payload.BatteryVoltage,
					SOSTriggered:   payload.SOSTriggered == 1,
					ReceivedAt:     receivedTime,
				}

				p.OutStream <- record

				if p.BroadcastTelemetry != nil {
					p.BroadcastTelemetry(record)
				}
			}
		}(i)
	}
	log.Printf("ETL Pipeline: %d workers siap beroperasi.", workerCount)
}

// StartBatchInserter menjalankan Micro-batch upsert ke PostgreSQL tiap 1 detik
func (p *Pipeline) StartBatchInserter() {
	go func() {
		buffer := make([]models.TelemetryRecord, 0, 50)
		ticker := time.NewTicker(1 * time.Second)
		defer ticker.Stop()

		for {
			select {
			case record := <-p.OutStream:
				buffer = append(buffer, record)
				if len(buffer) >= 50 {
					p.flushBuffer(&buffer)
				}
			case <-ticker.C:
				if len(buffer) > 0 {
					p.flushBuffer(&buffer)
				}
			}
		}
	}()
}

func (p *Pipeline) flushBuffer(buffer *[]models.TelemetryRecord) {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// Gunakan pgx.Batch + ON CONFLICT DO UPDATE agar saat Node WC reboot (Seq mulai dari #1 lagi),
	// PostgreSQL TIDAK gagal SQLSTATE 23505 melainkan memperbarui data dengan timestamp RTC terbaru.
	batch := &pgx.Batch{}
	upsertSQL := `
		INSERT INTO telemetry_records
			(node_id, node_code, sequence_no, water_level_cm, ammonia_ppm, h2s_ppm, battery_voltage, sos_triggered, received_at)
		VALUES
			($1, $2, $3, $4, $5, $6, $7, $8, $9)
		ON CONFLICT (node_code, sequence_no) DO UPDATE SET
			water_level_cm  = EXCLUDED.water_level_cm,
			ammonia_ppm     = EXCLUDED.ammonia_ppm,
			h2s_ppm         = EXCLUDED.h2s_ppm,
			battery_voltage = EXCLUDED.battery_voltage,
			sos_triggered   = EXCLUDED.sos_triggered,
			received_at     = EXCLUDED.received_at
	`
	for _, rec := range *buffer {
		batch.Queue(
			upsertSQL,
			rec.NodeID,
			rec.NodeCode,
			rec.SequenceNo,
			rec.WaterLevelCM,
			rec.AmmoniaPPM,
			rec.H2SPPM,
			rec.BatteryVoltage,
			rec.SOSTriggered,
			rec.ReceivedAt,
		)
	}

	br := p.DBPool.SendBatch(ctx, batch)
	okCount := 0
	var lastErr error
	for range *buffer {
		if _, err := br.Exec(); err != nil {
			lastErr = err
		} else {
			okCount++
		}
	}
	if err := br.Close(); err != nil && lastErr == nil {
		lastErr = err
	}

	if lastErr != nil {
		log.Printf("ETL Batch Upsert PARSIAL (%d/%d sukses): %v", okCount, len(*buffer), lastErr)
	} else {
		log.Printf("ETL Batch Insert SUKSES: %d records", okCount)
	}

	// Reset buffer
	*buffer = (*buffer)[:0]
}
