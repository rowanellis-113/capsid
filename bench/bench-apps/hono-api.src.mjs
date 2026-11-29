// Source module for the frozen v4 Hono API QPS workload.
// Bundled deterministically by bench/build-qps-hono.mjs against the pinned
// examples/hono-reference Hono package into bench/bench-apps/hono-api-bundle.mjs
// and bench/bench-apps/qps-worker.mjs.
import { Hono } from '../../examples/hono-reference/node_modules/hono/dist/index.js';

export const HONO_VERSION = '4.13.23';

function fnv1a32Hex(str) {
  let h = 0x811c9dc5;
  for (let i = 0; i < str.length; i++) {
    h = Math.imul(h ^ str.charCodeAt(i), 0x01000193);
  }
  return (h >>> 0).toString(16).padStart(8, '0');
}

const app = new Hono();

// Middleware 1: request trace propagation + response headers.
app.use('*', async (c, next) => {
  const trace = c.req.header('x-trace') || '';
  c.set('trace', trace);
  await next();
  c.header('cache-control', 'no-store');
  c.header('x-framework', 'hono-' + HONO_VERSION);
});

// Middleware 2: header inspection + context population.
app.use('*', async (c, next) => {
  const trace = c.get('trace') || '';
  const accept = c.req.header('accept') || '';
  const agent = c.req.header('user-agent') || '';
  c.set('reqMeta', { trace, accept, agent });
  await next();
});

function handleHonoOrders(c) {
  const tenant = c.req.param('tenant') || 'default';
  const offsetRaw = parseInt(c.req.param('offset') || '0', 10);
  const region = c.req.query('region') || 'us-east';
  const sort = c.req.query('sort') === 'asc' ? 'asc' : 'desc';
  const currency = c.req.query('currency') || 'USD';
  const limitRaw = parseInt(c.req.query('limit') || '8', 10);
  const limit = Number.isFinite(limitRaw) && limitRaw > 0 && limitRaw <= 32 ? limitRaw : 8;
  const offset = Number.isFinite(offsetRaw) && offsetRaw >= 0 && offsetRaw <= 10000 ? offsetRaw : 0;
  const { trace, accept, agent } = c.get('reqMeta') || { trace: '', accept: '', agent: '' };

  const items = new Array(limit);
  let subtotalCents = 0;
  for (let i = 0; i < limit; i++) {
    const rank = sort === 'desc' ? offset + limit - 1 - i : offset + i;
    const qty = (rank % 4) + 1;
    const unitCents = 1250 + ((rank * 137) % 900);
    const lineCents = qty * unitCents;
    subtotalCents += lineCents;
    items[i] = {
      id: `${tenant}-${rank}`,
      sku: `SKU-${1000 + rank}`,
      qty,
      unitCents,
      lineCents,
      tags: [region, rank % 2 === 0 ? 'priority' : 'standard'],
    };
  }
  const taxCents = Math.floor((subtotalCents * 825 + 5000) / 10000);
  const totalCents = subtotalCents + taxCents;
  const checksum = fnv1a32Hex(
    `hono|${tenant}|${region}|${trace}|${accept}|${agent}|${limit}|${offset}|${sort}|${currency}|${totalCents}`,
  );
  c.header('x-bench-checksum', checksum);
  return c.json({
    ok: true,
    framework: 'hono',
    tenant,
    region,
    currency,
    sort,
    pagination: { limit, offset, count: items.length },
    request: { trace, accept, agent },
    totals: { subtotalCents, taxCents, totalCents, checksum },
    items,
  });
}

// Managed Capsid strips /@capsid/orders before invoking fetch; other stacks see it intact.
// Registering both paths keeps route matching symmetric without allocating a cloned Request.
app.get('/bench/hono-api/tenants/:tenant/orders/:offset', handleHonoOrders);
app.get('/@capsid/orders/bench/hono-api/tenants/:tenant/orders/:offset', handleHonoOrders);

export function honoFetch(request) {
  return app.fetch(request);
}
