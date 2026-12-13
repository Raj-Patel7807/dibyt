-- Phase 11: the SHA-256 fingerprint of each agent's data-plane TLS certificate.
-- Receivers pin it, so a share download only talks to the real publisher agent.
ALTER TABLE devices ADD COLUMN data_fingerprint text CHECK (data_fingerprint ~ '^[0-9a-f]{64}$');
