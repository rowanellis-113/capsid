import { createHash } from 'workerlet:hashing';

// Trusted Binding mounted onto env.AUDIT via bindings.audit-log.envName.
// Demonstrates secret isolation inside the Binding Runtime and in-memory
// per-Worker state updated from ctx.waitUntil() background tail tasks.
//
// Note: computeDemoDigest() produces a demonstration SHA-256 digest prefixed
// with the isolated secret (not RFC 2104 HMAC), and entries live only in an
// in-memory Map for the lifetime of the current Worker process.
export default function createAuditLogBinding({ config, secrets }) {
  const service = config.service || 'audit-log';
  const auditSecret = (secrets.auditSecret || '').trim();
  const entries = new Map();

  function computeDemoDigest(text) {
    return createHash('sha256').update(`${auditSecret}:${service}:${text}`).digest();
  }

  return {
    digestCheck(text) {
      return {
        service,
        secretConfigured: auditSecret.length > 0,
        digest: computeDemoDigest(String(text)),
      };
    },

    record(item) {
      const id = String(item?.id || '');
      if (!id) {
        throw new TypeError('audit entry requires non-empty id');
      }
      const kind = String(item?.kind || 'unknown');
      const webhookStatus = Number(item?.webhookStatus || 0);
      const saved = {
        id,
        service,
        kind,
        webhookStatus,
        digest: computeDemoDigest(`${id}:${kind}:${webhookStatus}`),
      };
      entries.set(id, saved);
      return saved;
    },

    get(id) {
      return entries.get(String(id)) ?? null;
    },
  };
}
