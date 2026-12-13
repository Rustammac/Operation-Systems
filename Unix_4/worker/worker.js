const amqp = require('amqplib');
const os = require('os');

const RABBIT_URL = process.env.RABBIT_URL || 'amqp://lab:lab@rabbitmq:5672';
const TASKS_QUEUE = 'tasks';
const RESULTS_QUEUE = 'results';

const WORKER_ID = os.hostname();

// Медленно — и это нам как раз и нужно, чтобы была видна нагрузка.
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
  for (let n = from; n <= to; n++) {
    if (isPrime(n)) count++;
  }
  return count;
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
  // Если связь с брокером оборвалась — просто падаем, Docker перезапустит контейнер.
  conn.on('close', () => { console.error('Соединение закрыто'); process.exit(1); });

  const ch = await conn.createChannel();

  // assertQueue = "создай очередь, если её ещё нет".
  // durable: true = очередь переживёт перезапуск RabbitMQ.
  await ch.assertQueue(TASKS_QUEUE, { durable: true });
  await ch.assertQueue(RESULTS_QUEUE, { durable: true });

  // ВАЖНО: "не давай мне больше 1 неподтверждённой задачи за раз".
  // Без этого RabbitMQ сразу раздаст все задачи поровну, не глядя на то,
  // кто уже освободился (см. эксперимент в разделе 7).
  await ch.prefetch(1);

  console.log(`[${WORKER_ID}] Жду задачи в очереди "${TASKS_QUEUE}"...`);

  await ch.consume(TASKS_QUEUE, (msg) => {
    if (msg === null) return; // очередь удалили

    const task = JSON.parse(msg.content.toString());
    console.log(`[${WORKER_ID}] Взял кусок #${task.chunkIndex}: ${task.from}..${task.to}`);

    const started = Date.now();
    const count = countPrimes(task.from, task.to);
    const ms = Date.now() - started;

    const result = {
      jobId: task.jobId,
      chunkIndex: task.chunkIndex,
      from: task.from,
      to: task.to,
      count,
      worker: WORKER_ID,
      ms,
    };

    // Отправляем результат во вторую очередь...
    ch.sendToQueue(RESULTS_QUEUE, Buffer.from(JSON.stringify(result)), { persistent: true });
    // ...и только ПОСЛЕ этого подтверждаем, что задача выполнена.
    // Если worker умрёт до ack — RabbitMQ отдаст задачу другому.
    ch.ack(msg);

    console.log(`[${WORKER_ID}] Кусок #${task.chunkIndex} готов: ${count} простых за ${ms} мс`);
  }, { noAck: false }); // noAck: false = подтверждаем вручную через ch.ack()
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});