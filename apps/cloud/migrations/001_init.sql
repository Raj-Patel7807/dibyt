-- Dibyt cloud control plane, schema 1. Metadata only: no table stores file contents,
-- file lists or file bytes. Secrets (passwords, tokens, device credentials, share
-- tokens) are stored only as hashes.

CREATE TABLE accounts (
    id            text PRIMARY KEY CHECK (id ~ '^acc_[0-9A-HJKMNP-TV-Z]{26}$'),
    email         text NOT NULL CHECK (email = lower(email) AND length(email) BETWEEN 3 AND 254),
    password_hash text NOT NULL,
    created_at    timestamptz NOT NULL DEFAULT now(),
    disabled_at   timestamptz
);
CREATE UNIQUE INDEX accounts_email_key ON accounts (email);

CREATE TABLE sessions (
    id                 text PRIMARY KEY,
    account_id         text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    access_hash        bytea NOT NULL UNIQUE,
    access_expires_at  timestamptz NOT NULL,
    refresh_hash       bytea NOT NULL UNIQUE,
    refresh_expires_at timestamptz NOT NULL,
    created_at         timestamptz NOT NULL DEFAULT now(),
    revoked_at         timestamptz
);
CREATE INDEX sessions_account ON sessions (account_id);

-- Refresh tokens that were already rotated away. Presenting one again means it leaked:
-- the whole session is revoked.
CREATE TABLE used_refresh_tokens (
    refresh_hash bytea PRIMARY KEY,
    session_id   text NOT NULL REFERENCES sessions (id) ON DELETE CASCADE
);

CREATE TABLE devices (
    id               text PRIMARY KEY CHECK (id ~ '^dev_[0-9A-HJKMNP-TV-Z]{26}$'),
    account_id       text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    name             text NOT NULL CHECK (length(name) BETWEEN 1 AND 100),
    platform         text NOT NULL CHECK (platform IN ('linux', 'windows', 'macos', 'other')),
    agent_version    text NOT NULL CHECK (length(agent_version) BETWEEN 1 AND 32),
    contract_version integer NOT NULL CHECK (contract_version >= 1),
    data_endpoint    text CHECK (length(data_endpoint) <= 255),
    last_seen_at     timestamptz,
    created_at       timestamptz NOT NULL DEFAULT now(),
    revoked_at       timestamptz
);
CREATE INDEX devices_account ON devices (account_id, id DESC);

CREATE TABLE device_credentials (
    id          bigserial PRIMARY KEY,
    device_id   text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    secret_hash bytea NOT NULL UNIQUE,
    created_at  timestamptz NOT NULL DEFAULT now(),
    revoked_at  timestamptz
);
CREATE INDEX device_credentials_device ON device_credentials (device_id);

CREATE TABLE collections (
    id                  text PRIMARY KEY CHECK (id ~ '^col_[0-9A-HJKMNP-TV-Z]{26}$'),
    account_id          text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    publisher_device_id text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    name                text NOT NULL CHECK (length(name) BETWEEN 1 AND 128),
    current_manifest_id text,
    file_count          bigint NOT NULL CHECK (file_count >= 0),
    total_bytes         bigint NOT NULL CHECK (total_bytes >= 0),
    published_at        timestamptz NOT NULL DEFAULT now(),
    updated_at          timestamptz NOT NULL DEFAULT now(),
    unpublished_at      timestamptz
);
CREATE INDEX collections_account ON collections (account_id, id DESC);

-- Manifest totals only (U-007 default): the file list stays on the publisher agent.
CREATE TABLE manifests (
    id            text PRIMARY KEY CHECK (id ~ '^man_[0-9A-HJKMNP-TV-Z]{26}$'),
    collection_id text NOT NULL REFERENCES collections (id) ON DELETE CASCADE,
    version       integer NOT NULL CHECK (version >= 1),
    file_count    bigint NOT NULL CHECK (file_count >= 0),
    total_bytes   bigint NOT NULL CHECK (total_bytes >= 0),
    created_at    timestamptz NOT NULL DEFAULT now(),
    UNIQUE (collection_id, version)
);

CREATE TABLE shares (
    id             text PRIMARY KEY CHECK (id ~ '^shr_[0-9A-HJKMNP-TV-Z]{26}$'),
    collection_id  text NOT NULL REFERENCES collections (id) ON DELETE CASCADE,
    account_id     text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    token_hash     bytea NOT NULL UNIQUE,
    created_at     timestamptz NOT NULL DEFAULT now(),
    expires_at     timestamptz,
    max_downloads  integer CHECK (max_downloads > 0),
    download_count integer NOT NULL DEFAULT 0 CHECK (download_count >= 0),
    revoked_at     timestamptz
);
CREATE INDEX shares_account ON shares (account_id, id DESC);

CREATE TABLE transfers (
    id                    text PRIMARY KEY CHECK (id ~ '^trf_[0-9A-HJKMNP-TV-Z]{26}$'),
    account_id            text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    collection_id         text NOT NULL CHECK (collection_id ~ '^col_[0-9A-HJKMNP-TV-Z]{26}$'),
    manifest_id           text NOT NULL CHECK (manifest_id ~ '^man_[0-9A-HJKMNP-TV-Z]{26}$'),
    source_device_id      text,
    destination_device_id text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    share_id              text,
    state                 text NOT NULL CHECK (state IN ('queued', 'connecting', 'transferring', 'verifying',
                                                         'paused', 'completed', 'failed', 'canceled')),
    bytes_total           bigint NOT NULL CHECK (bytes_total >= 0),
    bytes_verified        bigint NOT NULL CHECK (bytes_verified >= 0 AND bytes_verified <= bytes_total),
    files_total           bigint NOT NULL CHECK (files_total >= 0),
    files_verified        bigint NOT NULL CHECK (files_verified >= 0 AND files_verified <= files_total),
    error_code            text,
    created_at            timestamptz NOT NULL DEFAULT now(),
    updated_at            timestamptz NOT NULL DEFAULT now(),
    reported_at           timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX transfers_account ON transfers (account_id, id DESC);

CREATE TABLE events (
    id             text PRIMARY KEY CHECK (id ~ '^evt_[0-9A-HJKMNP-TV-Z]{26}$'),
    account_id     text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    device_id      text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    sequence       bigint NOT NULL CHECK (sequence > 0),
    type           text NOT NULL CHECK (type IN ('device.online', 'device.offline', 'collection.published',
                                                 'collection.unpublished', 'transfer.created',
                                                 'transfer.state_changed', 'transfer.progress',
                                                 'command.state_changed')),
    occurred_at    timestamptz NOT NULL,
    received_at    timestamptz NOT NULL DEFAULT now(),
    transfer_id    text,
    command_id     text,
    collection_id  text,
    data           jsonb NOT NULL DEFAULT '{}' CHECK (octet_length(data::text) <= 4096),
    UNIQUE (device_id, sequence)
);
CREATE INDEX events_account ON events (account_id, id DESC);

-- Command queue (delivery and acknowledgement arrive in Phase 08).
CREATE TABLE commands (
    id               text PRIMARY KEY CHECK (id ~ '^cmd_[0-9A-HJKMNP-TV-Z]{26}$'),
    account_id       text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    type             text NOT NULL CHECK (type IN ('pause', 'resume', 'cancel', 'retry')),
    transfer_id      text NOT NULL REFERENCES transfers (id) ON DELETE CASCADE,
    target_device_id text NOT NULL REFERENCES devices (id) ON DELETE CASCADE,
    issued_by        text NOT NULL REFERENCES accounts (id) ON DELETE CASCADE,
    state            text NOT NULL CHECK (state IN ('pending', 'delivered', 'acknowledged', 'completed',
                                                    'failed', 'rejected', 'expired')),
    created_at       timestamptz NOT NULL DEFAULT now(),
    expires_at       timestamptz NOT NULL,
    delivered_at     timestamptz,
    acknowledged_at  timestamptz,
    finished_at      timestamptz,
    result_code      text,
    result_message   text CHECK (length(result_message) <= 500)
);

CREATE TABLE audit_log (
    id         bigserial PRIMARY KEY,
    account_id text REFERENCES accounts (id) ON DELETE CASCADE,
    device_id  text,
    action     text NOT NULL,
    target_id  text,
    ip         text,
    created_at timestamptz NOT NULL DEFAULT now()
);
CREATE INDEX audit_account ON audit_log (account_id, id DESC);

-- Replay protection for retried POSTs (Idempotency-Key header), kept 24 hours.
CREATE TABLE idempotency_keys (
    principal  text NOT NULL,
    key        text NOT NULL CHECK (length(key) BETWEEN 1 AND 128),
    route      text NOT NULL,
    status     integer NOT NULL,
    body       text NOT NULL,
    created_at timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (principal, key)
);
