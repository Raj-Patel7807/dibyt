-- Phase 08: agent sync and remote commands.

-- Agents send transfer snapshots with a version that only goes up. A report with a
-- version that is not newer than the stored one arrived late and is ignored.
ALTER TABLE transfers ADD COLUMN report_version bigint NOT NULL DEFAULT 0 CHECK (report_version >= 0);

-- Command delivery looks up open commands per device; the website lists them per transfer.
CREATE INDEX commands_open ON commands (target_device_id, id) WHERE state IN ('pending', 'delivered');
CREATE INDEX commands_transfer ON commands (transfer_id, id DESC);
