import { Readable } from 'node:stream';
import { parse } from 'csv-parse/sync';
import { getStreamAsBuffer } from 'get-stream';
import { nanoid } from 'nanoid';

export default {
  async fetch(request) {
    const bytes = Buffer.from(await request.arrayBuffer());
    // Split the first UTF-8 character across two Node stream chunks.
    const stream = Readable.from([bytes.subarray(0, 1), bytes.subarray(1)]);
    const csv = await getStreamAsBuffer(stream);
    return Response.json({
      id: nanoid(16),
      rows: parse(csv, { columns: ['item', 'count'], cast: true }),
    });
  },
};
