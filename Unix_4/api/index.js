const express = require('express');
const amqp = require('amqplib');
const crypto = require('crypto');
const path = require('path');

const PORT = 3000;
const RABBIT_URL = process.env.RABBIT_URL || 'amqp://lab:lab@rabbitmq:5672';
const TASKS_QUEUE = 'tasks';
const RESULTS_QUEUE = 'results';

const jobs = new Map();
let channel;

async function connectWithRetry() {
  for (let attempt = 1; ; attempt++) {
    try {
      return await amqp.connect(RABBIT_URL);
    } catch (err) {
      console.log(`RabbitMQ недоступен (попытка ${attempt}), жду 2 сек...`);
      await new Promise((resolve) => setTimeout(resolve, 2000));
    }
  }
}

function handleResult(msg) {
  if (msg === null) return;
  const r = JSON.parse(msg.content.toString());
  const job = jobs.get(r.jobId);

  if (job) {
    const chunk = job.chunks[r.chunkIndex];

    if (chunk && chunk.status !== 'done') {
      chunk.status = 'done';
      chunk.count = r.count;
      chunk.worker = r.worker;
      chunk.ms = r.ms;
      job.doneChunks++;
      job.totalPrimes += r.count;
      if (r.largest > job.largestPrime) {
        job.largestPrime = r.largest;
      }
      if (job.doneChunks === job.chunks.length) {
        job.finishedAt = Date.now();
        console.log(`Задание ${job.id} готово: ${job.totalPrimes} простых`);
      }
    }
  }
  channel.ack(msg);
}

// ---------- HTTP ----------
const app = express();
app.use(express.json());
app.use(express.static(path.join(__dirname, 'public')));

app.post('/api/jobs', (req, res) => {
  const from = Number(req.body?.from);
  const to = Number(req.body?.to);
  const chunks = Number(req.body?.chunks);

  if (![from, to, chunks].every(Number.isInteger) || from < 1 || to < from || chunks < 1 || chunks > 1000) {
    return res.status(400).json({ error: 'Нужны целые from >= 1, to >= from и chunks от 1 до 1000' });
  }
  if (to - from > 500_000_000) {
    return res.status(400).json({ error: 'Слишком большой диапазон (максимум 500 млн)' });
  }

  const jobId = crypto.randomUUID();
  const job = {
    id: jobId,
    from,
    to,
    chunks: [],
    doneChunks: 0,
    totalPrimes: 0,
     largestPrime: null,
    startedAt: Date.now(),
    finishedAt: null,
  };
  jobs.set(jobId, job);

  const size = Math.ceil((to - from + 1) / chunks);
  for (let start = from, i = 0; start <= to; start += size, i++) {
    const end = Math.min(start + size - 1, to);
    job.chunks.push({ index: i, from: start, to: end, status: 'queued', count: null, worker: null, ms: null });

    const task = { jobId, chunkIndex: i, from: start, to: end };
    channel.sendToQueue(TASKS_QUEUE, Buffer.from(JSON.stringify(task)), { persistent: true });
  }

  console.log(`Новое задание ${jobId}: ${from}..${to}, кусков: ${job.chunks.length}`);
  res.status(202).json({ jobId, chunks: job.chunks.length });
});

app.get('/api/jobs/:id', (req, res) => {
  const job = jobs.get(req.params.id);
  if (!job) return res.status(404).json({ error: 'Задание не найдено' });

  const elapsedMs = (job.finishedAt ?? Date.now()) - job.startedAt;
  res.json({ ...job, elapsedMs });
});

async function main() {
  const conn = await connectWithRetry();
  conn.on('close', () => { console.error('Соединение с RabbitMQ закрыто'); process.exit(1); });

  channel = await conn.createChannel();
  await channel.assertQueue(TASKS_QUEUE, { durable: true });
  await channel.assertQueue(RESULTS_QUEUE, { durable: true });
  await channel.consume(RESULTS_QUEUE, handleResult, { noAck: false });

  app.listen(PORT, () => console.log(`API слушает порт ${PORT}`));
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
