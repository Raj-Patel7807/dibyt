-- Bytes safely stored by the receiver, including unfinished files. bytes_verified only
-- moves when a whole file is complete. NULL when the agent does not report it.
ALTER TABLE transfers ADD COLUMN bytes_durable bigint
    CHECK (bytes_durable BETWEEN bytes_verified AND bytes_total);
