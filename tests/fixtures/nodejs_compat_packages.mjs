import { Readable } from 'node:stream';
import { parse } from 'csv-parse/sync';
import { getStreamAsBuffer } from 'get-stream';
import { H3, getQuery } from 'h3';
import { nanoid } from 'nanoid';
import { Request as FetchRequest } from 'node-fetch-native';
import { createFetch } from 'ofetch';
import { createElement } from 'react';
import { renderToReadableStream } from 'react-dom/server';
import { createMemo } from 'solid-js';
import { FastResponse } from 'srvx';

const app = new H3();
app.get('/summary', (event) => {
  const { total } = getQuery(event);
  return FastResponse.json({ title: `<items> & ${total}` });
});

// Route ofetch through the bundled H3 app so this test needs no outbound network.
const getSummary = createFetch({
  fetch: (url, options) => app.fetch(new FetchRequest(url, options)),
});

export default {
  async fetch(request) {
    const bytes = Buffer.from(await request.arrayBuffer());
    // Split the first UTF-8 character across two Node stream chunks.
    const stream = Readable.from([bytes.subarray(0, 1), bytes.subarray(1)]);
    const csv = await getStreamAsBuffer(stream);
    const rows = parse(csv, { columns: ['item', 'count'], cast: true });
    const total = createMemo(() => rows.reduce((n, row) => n + row.count, 0));
    const { title } = await getSummary('https://app.example/summary', {
      query: { total: total() },
    });
    const html = await renderToReadableStream(createElement('p', null, title));
    return Response.json({ id: nanoid(16), rows, markup: await new Response(html).text() });
  },
};
