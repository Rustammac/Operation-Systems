const amqp = require('amqplib');
const os = require('os');
const RABBIT_URL = process.env.RABBIT_URL || 'amqp://lab:lab@rabbitmq:5672';
const TASKS_QUEUE = 'tasks';
const RESULTS_QUEUE = 'results';
const WORKER_ID = os.hostname();

function isPrime(n) {
  if (n < 2) return false;
  if (n % 2 === 0) return n === 2;
  for (let d = 3; d * d <= n; d += 2) {
    if (n % d === 0) return false;
  }
  return true;
}

function countPrimes(from, to) {
  let count = 0;
  let largest = null;
  for (let n = from; n <= to; n++) {
    if (isPrime(n)) {
      count++;
      largest = n;
  }
  }
  return { count, largest };
}


async function connectWithRetry() {
  for (let attempt = 1; ; attempt++) {
    try {
      return await amqp.connect(RABBIT_URL);
    } catch (err) {
      console.log(`[${WORKER_ID}] RabbitMQ недоступен (попытка ${attempt}), жду 2 сек...`);
      await new Promise((resolve) => setTimeout(resolve, 2000));
    }
  }
}

async function main() {
  const conn = await connectWithRetry();
  conn.on('close', () => { console.error('Соединение закрыто'); process.exit(1); });

  const ch = await conn.createChannel();

  await ch.assertQueue(TASKS_QUEUE, { durable: true });
  await ch.assertQueue(RESULTS_QUEUE, { durable: true });
  await ch.prefetch(1);

  console.log(`[${WORKER_ID}] Жду задачи в очереди "${TASKS_QUEUE}"...`);

  await ch.consume(TASKS_QUEUE, (msg) => {
    if (msg === null) return;

    const task = JSON.parse(msg.content.toString());
    console.log(`[${WORKER_ID}] Взял кусок #${task.chunkIndex}: ${task.from}..${task.to}`);

    const started = Date.now();
    const {count, largest} = countPrimes(task.from, task.to);
    const ms = Date.now() - started;

    const result = {
      jobId: task.jobId,
      chunkIndex: task.chunkIndex,
      from: task.from,
      to: task.to,
      count,
      largest,
      worker: WORKER_ID,
      ms,
    };

    ch.sendToQueue(RESULTS_QUEUE, Buffer.from(JSON.stringify(result)), { persistent: true });
    ch.ack(msg);

    console.log(`[${WORKER_ID}] Кусок #${task.chunkIndex} готов: ${count} простых за ${ms} мс`);
  }, { noAck: false });
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
