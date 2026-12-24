import { parentPort, workerData } from 'node:worker_threads';

const { default: app } = await import(workerData.bundle);
const results = [];
for (const body of workerData.inputs) {
  const request = new Request('http://127.0.0.1/', { method: 'POST', body });
  const response = await app.fetch(request);
  results.push({ status: response.status, body: await response.text() });
}
parentPort.postMessage(results);
