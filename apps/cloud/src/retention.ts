import type { Db } from './db.ts';

export interface RetentionPolicy {
  eventDays: number; // agent events and finished commands
  auditDays: number; // security audit log
}

// Deletes data past its retention period. Safe to run at any time.
export async function runRetention(db: Db, policy: RetentionPolicy): Promise<Record<string, number>> {
  const run = async (sql: string, args: unknown[] = []) => (await db.query(sql, args)).rowCount ?? 0;
  return {
    idempotency_keys: await run("DELETE FROM idempotency_keys WHERE created_at < now() - interval '24 hours'"),
    sessions: await run(
      "DELETE FROM sessions WHERE refresh_expires_at < now() - interval '7 days' OR revoked_at < now() - interval '7 days'"),
    events: await run("DELETE FROM events WHERE received_at < now() - make_interval(days => $1)", [policy.eventDays]),
    audit_log: await run("DELETE FROM audit_log WHERE created_at < now() - make_interval(days => $1)", [policy.auditDays]),
    grants: await run("DELETE FROM grants WHERE expires_at < now() - interval '7 days'"),
    commands: await run("DELETE FROM commands WHERE finished_at < now() - make_interval(days => $1)", [policy.eventDays]),
  };
}
