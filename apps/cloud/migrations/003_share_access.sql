-- Phase 09: share link options and download grants.

-- scope: 'view' shows metadata only; 'download' also lets a receiver agent download.
-- require_login: only a receiver whose agent is linked to a Dibyt account may download.
ALTER TABLE shares ADD COLUMN scope text NOT NULL DEFAULT 'download' CHECK (scope IN ('view', 'download'));
ALTER TABLE shares ADD COLUMN require_login boolean NOT NULL DEFAULT false;

-- A grant lets one receiver agent download one collection directly from the publisher
-- agent for a short time. Only the hash of its token is stored. The publisher agent asks
-- the cloud to check the token, so revoking the share or unpublishing ends it at once.
CREATE TABLE grants (
    id                 text PRIMARY KEY CHECK (id ~ '^grt_[0-9a-f]{32}$'),
    share_id           text NOT NULL REFERENCES shares (id) ON DELETE CASCADE,
    collection_id      text NOT NULL REFERENCES collections (id) ON DELETE CASCADE,
    manifest_id        text NOT NULL CHECK (manifest_id ~ '^man_[0-9A-HJKMNP-TV-Z]{26}$'),
    source_device_id   text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    receiver_device_id text REFERENCES devices (id) ON DELETE SET NULL,
    token_hash         bytea NOT NULL UNIQUE,
    created_at         timestamptz NOT NULL DEFAULT now(),
    expires_at         timestamptz NOT NULL,
    last_used_at       timestamptz
);
CREATE INDEX grants_share ON grants (share_id);
