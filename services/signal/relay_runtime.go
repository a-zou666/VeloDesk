package main

import (
	"context"
	"errors"
	"net"
	"os"
	"strconv"
	"strings"
	"time"
)

const (
	defaultRelayBatch          = 32
	maxRelayBatch              = 256
	defaultRelayReceiveBuffer  = 2 << 20
	defaultRelaySendBuffer     = 2 << 20
	defaultRelayStatsInterval  = time.Minute
	defaultRelayRoomLimit      = 64
	defaultTurnAllocationLimit = 128
	defaultRelayBatchEnabled   = true
	defaultDiagnosticJournal   = false
	defaultDiagnosticSamples   = false
)

func relayEnvInt(name string, fallback, minValue int) int {
	raw := strings.TrimSpace(os.Getenv(name))
	if raw == "" {
		return fallback
	}
	value, err := strconv.Atoi(raw)
	if err != nil || value < minValue {
		return fallback
	}
	return value
}

func relayEnvBool(name string, fallback bool) bool {
	raw := strings.ToLower(strings.TrimSpace(os.Getenv(name)))
	if raw == "" {
		return fallback
	}
	switch raw {
	case "1", "true", "yes", "on":
		return true
	case "0", "false", "no", "off":
		return false
	default:
		return fallback
	}
}

func relayBatchSize() int {
	return min(relayEnvInt("RDPPLUS_RELAY_BATCH", defaultRelayBatch, 1), maxRelayBatch)
}

func relayBatchEnabled() bool {
	return relayEnvBool("RDPPLUS_RELAY_BATCH_ENABLED", defaultRelayBatchEnabled)
}

func configuredRelayRoomLimit() int {
	return relayEnvInt("RDPPLUS_MAX_ROOMS", defaultRelayRoomLimit, 1)
}

func maxTurnAllocations() int {
	return relayEnvInt("RDPPLUS_MAX_TURN_ALLOCATIONS", defaultTurnAllocationLimit, 1)
}

func relayStatsInterval() time.Duration {
	raw := strings.TrimSpace(os.Getenv("RDPPLUS_RELAY_STATS_INTERVAL"))
	if raw == "" {
		return defaultRelayStatsInterval
	}
	d, err := time.ParseDuration(raw)
	if err != nil || d <= 0 {
		return defaultRelayStatsInterval
	}
	return d
}

func diagnosticJournalEnabled() bool {
	return relayEnvBool("RDPPLUS_DIAG_JOURNAL", defaultDiagnosticJournal)
}

func diagnosticSamplesEnabled() bool {
	return relayEnvBool("RDPPLUS_DIAG_SAMPLES", defaultDiagnosticSamples)
}

func configureRelayUDP(conn *net.UDPConn) error {
	if conn == nil {
		return errors.New("nil relay UDP connection")
	}
	if err := conn.SetReadBuffer(relayEnvInt("RDPPLUS_RELAY_RCVBUF", defaultRelayReceiveBuffer, 64<<10)); err != nil {
		return err
	}
	if err := conn.SetWriteBuffer(relayEnvInt("RDPPLUS_RELAY_SNDBUF", defaultRelaySendBuffer, 64<<10)); err != nil {
		return err
	}
	return nil
}

// runMaintenance is kept as a method on rdptRelay so the public server can own
// its lifetime and cancel it together with the TURN server.
func (r *rdptRelay) runMaintenance(ctx context.Context) {
	if r == nil {
		return
	}
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	interval := relayStatsInterval()
	lastStats := time.Time{}
	for {
		select {
		case <-ctx.Done():
			return
		case now := <-ticker.C:
			now = now.UTC()
			r.mu.Lock()
			r.sweep(now)
			r.mu.Unlock()
			if lastStats.IsZero() || now.Sub(lastStats) >= interval {
				r.logStats(now)
				lastStats = now
			}
		}
	}
}
