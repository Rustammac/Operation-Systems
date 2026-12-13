# Гайд: микросервис «Поиск простых чисел» на Node.js + RabbitMQ + Docker

Цель: собрать своими руками сервис из трёх типов контейнеров (API, брокер, работник),
где работников можно запускать в любом количестве и нагрузка распределяется между ними.

Двигайся по шагам. После каждого шага есть блок **✅ Проверка**: не переходи дальше,
пока проверка не прошла. Код лучше перепечатывать руками, а не копировать:
так он лучше запоминается, а на защите будут спрашивать именно про него.

---

## 0. Что мы строим

```
                        ┌───────────────────────────────────────┐
                        │              RabbitMQ                 │
 Браузер ──HTTP──▶ API ─┼─▶ очередь "tasks"   ──▶ worker #1     │
   ▲                ▲   │                     ──▶ worker #2     │
   │                │   │                     ──▶ worker #N     │
   │                └───┼── очередь "results" ◀── (все worker'ы) │
   └── опрос статуса    └───────────────────────────────────────┘
```

Как это работает:

1. Пользователь на веб-странице вводит диапазон (например, от 1 до 50 000 000) и число кусков (например, 50).
2. **API** делит диапазон на 40 кусков и кладёт **40 сообщений** в очередь `tasks`.
3. **Работники** (worker'ы) забирают сообщения по одному, считают простые числа в своём куске
   и кладут ответ в очередь `results`.
4. **API** слушает `results`, собирает ответы и складывает их в итоговую сумму.
5. Страница раз в полсекунды спрашивает у API, как идут дела, и рисует таблицу:
   какой кусок, **каким работником** и за сколько посчитан.

Форматы сообщений (договоримся заранее, это наш «протокол»):

```jsonc
// в очередь tasks (API → worker)
{ "jobId": "c0ffee...", "chunkIndex": 3, "from": 1500001, "to": 2000000 }

// в очередь results (worker → API)
{ "jobId": "c0ffee...", "chunkIndex": 3, "from": 1500001, "to": 2000000,
  "count": 31234, "worker": "a1b2c3d4e5f6", "ms": 412 }
```

Итоговая структура проекта:

```
Unix_4/
├── docker-compose.yml
├── api/
│   ├── Dockerfile
│   ├── package.json
│   ├── index.js
│   └── public/
│       └── index.html
└── worker/
    ├── Dockerfile
    ├── package.json
    └── worker.js
```

---

## 1. Подготовка

1. Запусти **Docker Desktop** и дождись, пока внизу слева появится зелёный статус *Engine running*.
2. Открой PowerShell в папке `C:\Users\New\Desktop\Unix_4` и проверь:

```powershell
docker --version
docker compose version
```

3. Создай папки:

```powershell
mkdir api, api\public, worker
```

> Node.js на компьютер ставить **не нужно**: всё будет устанавливаться и запускаться внутри контейнеров.

---

## 2. Шаг 1: запускаем только брокер RabbitMQ

Начнём с самого простого: поднимем брокер и посмотрим на него глазами.

Создай `docker-compose.yml` в корне проекта:

```yaml
services:
  rabbitmq:
    image: rabbitmq:4-management   # "-management" = с веб-панелью управления
    environment:
      RABBITMQ_DEFAULT_USER: lab
      RABBITMQ_DEFAULT_PASS: lab
    ports:
      - "15672:15672"              # веб-панель: http://localhost:15672
    healthcheck:                   # как Docker поймёт, что RabbitMQ готов
      test: ["CMD", "rabbitmq-diagnostics", "-q", "ping"]
      interval: 5s
      timeout: 5s
      retries: 12
    restart: unless-stopped        # поднимать брокер после перезагрузки/падения
```

Запусти:

```powershell
docker compose up
```

Первый раз Docker скачает образ (это займёт минуту-две). Когда в логах перестанут бежать строчки, открой
**http://localhost:15672** и войди под `lab` / `lab`.

**Пощупай руками:**
- Вкладка **Queues and Streams** → внизу *Add a new queue* → имя `test` → *Add queue*.
- Открой очередь `test` → раздел *Publish message* → напиши в *Payload* `привет` → *Publish message*.
- Посмотри: в колонке *Ready* у очереди стало `1`. Сообщение лежит в очереди и ждёт, пока его заберут.
- Раздел *Get messages* → *Get Message(s)*: ты «прочитал» сообщение вручную.
- Удали очередь `test` (внизу страницы очереди *Delete*).

Останови всё: `Ctrl+C` в окне с логами.

**✅ Проверка:** веб-панель открывается, ты умеешь положить сообщение в очередь и достать его.

> 💡 Порт `5672` (протокол AMQP, по нему ходят программы) мы **не** пробрасываем наружу:
> API и worker'ы будут обращаться к брокеру изнутри сети Docker по имени `rabbitmq`.
> Наружу торчит только веб-панель `15672`.

---

## 3. Шаг 2: работник (worker)

### 3.1. `worker/package.json`

```json
{
  "name": "primes-worker",
  "version": "1.0.0",
  "main": "worker.js",
  "dependencies": {
    "amqplib": "^0.10.4"
  }
}
```

`amqplib` — библиотека для работы с RabbitMQ из Node.js.

### 3.2. `worker/worker.js`

Разберём код по частям, а потом соберём целиком.

**Часть 1: настройки и подсчёт простых чисел.** Это вообще не про микросервисы, обычная функция.

```js
const amqp = require('amqplib');
const os = require('os');

const RABBIT_URL = process.env.RABBIT_URL || 'amqp://lab:lab@rabbitmq:5672';
const TASKS_QUEUE = 'tasks';
const RESULTS_QUEUE = 'results';

// Внутри контейнера hostname = короткий ID контейнера, у каждой реплики он свой.
// По нему мы будем видеть, КАКОЙ работник выполнил задачу.
const WORKER_ID = os.hostname();

// Проверка на простоту перебором делителей до корня из n.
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
```

**Часть 2: подключение с повторными попытками.** Брокер может стартовать позже, чем работник,
поэтому, если подключиться не вышло, пробуем ещё раз через 2 секунды.

```js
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
```

**Часть 3: главное — слушаем очередь.**

```js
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
```

Собери три части в один файл `worker/worker.js` в этом же порядке.

### 3.3. `worker/Dockerfile`

```dockerfile
FROM node:24-alpine

WORKDIR /app

# Сначала копируем только package.json и ставим зависимости.
# Docker кэширует этот слой: если код поменялся, а зависимости нет,
# npm install при пересборке заново не запустится.
COPY package.json ./
RUN npm install --omit=dev

COPY worker.js ./

CMD ["node", "worker.js"]
```

### 3.4. Добавь worker в `docker-compose.yml`

Допиши в раздел `services:` (с тем же отступом, что и `rabbitmq:`):

```yaml
  worker:
    build: ./worker                  # собрать образ из папки worker
    environment:
      RABBIT_URL: amqp://lab:lab@rabbitmq:5672
    depends_on:
      rabbitmq:
        condition: service_healthy   # стартовать, когда healthcheck брокера зелёный
    restart: unless-stopped          # если упал — перезапустить
```

Обрати внимание: у worker'а **нет** `ports:` и **нет** `container_name:`. Иначе две реплики
подрались бы за один порт или одно имя, и `--scale` бы не сработал.

### 3.5. Запуск и проверка

```powershell
docker compose up --build --scale worker=2
```

В логах должно появиться два разных `Жду задачи в очереди "tasks"...` с разными ID.

**Пощупай руками (тестируем worker без API!):**

1. В веб-панели открой очередь `tasks`: в колонке *Consumers* должно быть `2`.
2. *Publish message* → Payload:
   ```json
   {"jobId":"test","chunkIndex":0,"from":1,"to":1000000}
   ```
   → *Publish message*.
3. В логах один из worker'ов напишет, что взял кусок, а потом `78498 простых`
   (именно столько простых чисел до миллиона).
4. Опубликуй ещё несколько сообщений подряд (поменяй `chunkIndex`) и посмотри, как они
   распределяются между двумя worker'ами.
5. Открой очередь `results` → *Get messages*: там лежат ответы worker'ов.

**✅ Проверка:** worker'ы берут задачи по очереди и пишут ответы в `results`.

---

## 4. Шаг 3: управляющий сервис (API)

### 4.1. `api/package.json`

```json
{
  "name": "primes-api",
  "version": "1.0.0",
  "main": "index.js",
  "dependencies": {
    "amqplib": "^0.10.4",
    "express": "^5.1.0"
  }
}
```

### 4.2. `api/index.js`

Что делает API:
- `POST /api/jobs`: принимает `{ from, to, chunks }`, режет диапазон на куски и отправляет их в `tasks`;
- `GET /api/jobs/:id`: отдаёт текущее состояние задания;
- в фоне слушает очередь `results` и обновляет состояние заданий;
- раздаёт статическую веб-страницу из папки `public`.

```js
const express = require('express');
const amqp = require('amqplib');
const crypto = require('crypto');
const path = require('path');

const PORT = 3000;
const RABBIT_URL = process.env.RABBIT_URL || 'amqp://lab:lab@rabbitmq:5672';
const TASKS_QUEUE = 'tasks';
const RESULTS_QUEUE = 'results';

// Все задания храним прямо в памяти процесса. Для лабы этого достаточно
// (подумай, почему из-за этого API нельзя просто так реплицировать — см. вопросы к защите).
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

// ---------- Обработка результатов от worker'ов ----------
function handleResult(msg) {
  const r = JSON.parse(msg.content.toString());
  const job = jobs.get(r.jobId);

  if (job) {
    const chunk = job.chunks[r.chunkIndex];
    // Защита от дублей: если worker упал после отправки результата, но до ack,
    // задачу посчитают ещё раз и придёт второй результат. Второй раз не прибавляем.
    if (chunk && chunk.status !== 'done') {
      chunk.status = 'done';
      chunk.count = r.count;
      chunk.worker = r.worker;
      chunk.ms = r.ms;
      job.doneChunks++;
      job.totalPrimes += r.count;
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
  const from = Number(req.body.from);
  const to = Number(req.body.to);
  const chunks = Number(req.body.chunks);

  // Проверяем входные данные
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
    startedAt: Date.now(),
    finishedAt: null,
  };
  jobs.set(jobId, job);

  // Режем диапазон на куски примерно одинакового размера
  const size = Math.ceil((to - from + 1) / chunks);
  for (let start = from, i = 0; start <= to; start += size, i++) {
    const end = Math.min(start + size - 1, to);
    job.chunks.push({ index: i, from: start, to: end, status: 'queued', count: null, worker: null, ms: null });

    const task = { jobId, chunkIndex: i, from: start, to: end };
    channel.sendToQueue(TASKS_QUEUE, Buffer.from(JSON.stringify(task)), { persistent: true });
  }

  console.log(`Новое задание ${jobId}: ${from}..${to}, кусков: ${job.chunks.length}`);
  res.status(202).json({ jobId, chunks: job.chunks.length }); // 202 Accepted = "принято в работу"
});

app.get('/api/jobs/:id', (req, res) => {
  const job = jobs.get(req.params.id);
  if (!job) return res.status(404).json({ error: 'Задание не найдено' });

  const elapsedMs = (job.finishedAt ?? Date.now()) - job.startedAt;
  res.json({ ...job, elapsedMs });
});

// ---------- Запуск ----------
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
```

### 4.3. `api/Dockerfile`

```dockerfile
FROM node:24-alpine

WORKDIR /app

COPY package.json ./
RUN npm install --omit=dev

COPY index.js ./
COPY public ./public

EXPOSE 3000
CMD ["node", "index.js"]
```

### 4.4. Добавь API в `docker-compose.yml`

```yaml
  api:
    build: ./api
    environment:
      RABBIT_URL: amqp://lab:lab@rabbitmq:5672
    ports:
      - "3000:3000"                  # http://localhost:3000
    depends_on:
      rabbitmq:
        condition: service_healthy
    restart: unless-stopped
```

### 4.5. Временная заглушка страницы

Чтобы `COPY public` не упал, положи пока в `api/public/index.html` одну строку:

```html
<h1>Скоро здесь будет интерфейс</h1>
```

### 4.6. Проверка без интерфейса

```powershell
docker compose up --build --scale worker=2
```

В **другом** окне PowerShell отправь задание. В Windows PowerShell 5.1 используем `Invoke-RestMethod`,
потому что `curl` там — это псевдоним совсем другой команды:

```powershell
$job = Invoke-RestMethod -Method Post -Uri http://localhost:3000/api/jobs -ContentType 'application/json' -Body '{"from":1,"to":5000000,"chunks":10}'
```

Через пару секунд спроси результат:

```powershell
Invoke-RestMethod http://localhost:3000/api/jobs/$($job.jobId)
```

Посмотри на поле `chunks`: у кусков в поле `worker` должны встречаться **разные** ID.
Для диапазона 1..5 000 000 правильный ответ: `totalPrimes = 348513`.

**✅ Проверка:** задание считается, ответ правильный, куски выполнены разными worker'ами.

---

## 5. Шаг 4: веб-страница

Замени `api/public/index.html` на нормальную страницу. Здесь нет ничего про микросервисы:
просто форма, кнопка и таблица, которая обновляется каждые 300 мс.

```html
<!DOCTYPE html>
<html lang="ru">
<head>
  <meta charset="UTF-8">
  <title>Простые числа — распределённый подсчёт</title>
  <style>
    body { font-family: system-ui, sans-serif; max-width: 900px; margin: 30px auto; padding: 0 16px; }
    form { display: flex; gap: 12px; align-items: end; flex-wrap: wrap; margin-bottom: 20px; }
    label { display: flex; flex-direction: column; font-size: 14px; gap: 4px; }
    input { padding: 6px; width: 140px; }
    button { padding: 8px 16px; cursor: pointer; }
    #summary { font-size: 18px; margin: 16px 0; }
    #error { color: #c00; }
    table { border-collapse: collapse; width: 100%; font-size: 14px; }
    th, td { border: 1px solid #ddd; padding: 4px 8px; text-align: right; }
    th { background: #f3f3f3; }
    td.worker { font-family: monospace; text-align: left; }
    .queued { color: #999; }
  </style>
</head>
<body>
  <h1>Распределённый подсчёт простых чисел</h1>

  <form id="form">
    <label>От <input id="from" type="number" value="1" min="1"></label>
    <label>До <input id="to" type="number" value="20000000" min="1"></label>
    <label>Кусков <input id="chunks" type="number" value="40" min="1" max="1000"></label>
    <button type="submit">Посчитать</button>
  </form>

  <div id="error"></div>
  <div id="summary"></div>

  <table>
    <thead>
      <tr><th>#</th><th>Диапазон</th><th>Работник</th><th>Найдено</th><th>Время, мс</th></tr>
    </thead>
    <tbody id="rows"></tbody>
  </table>

  <script>
    let timer = null;

    // Один и тот же ID работника — всегда один и тот же цвет
    function colorFor(id) {
      let h = 0;
      for (const c of id) h = (h * 31 + c.charCodeAt(0)) % 360;
      return `hsl(${h}, 70%, 85%)`;
    }

    function render(job) {
      const workers = new Set(job.chunks.filter(c => c.worker).map(c => c.worker));
      const status = job.finishedAt ? '✅ Готово' : '⏳ Считаем...';
      document.getElementById('summary').innerHTML =
        `${status} — кусков: ${job.doneChunks} / ${job.chunks.length}, ` +
        `простых чисел: <b>${job.totalPrimes.toLocaleString('ru')}</b>, ` +
        `время: <b>${(job.elapsedMs / 1000).toFixed(2)} с</b>, ` +
        `работников участвовало: <b>${workers.size}</b>`;

      document.getElementById('rows').innerHTML = job.chunks.map(c => c.status === 'done'
        ? `<tr><td>${c.index}</td><td>${c.from}..${c.to}</td>
             <td class="worker" style="background:${colorFor(c.worker)}">${c.worker}</td>
             <td>${c.count}</td><td>${c.ms}</td></tr>`
        : `<tr class="queued"><td>${c.index}</td><td>${c.from}..${c.to}</td>
             <td class="worker">в очереди…</td><td></td><td></td></tr>`
      ).join('');
    }

    async function poll(jobId) {
      const res = await fetch(`/api/jobs/${jobId}`);
      const job = await res.json();
      render(job);
      if (job.finishedAt) clearInterval(timer);
    }

    document.getElementById('form').addEventListener('submit', async (e) => {
      e.preventDefault();
      document.getElementById('error').textContent = '';
      clearInterval(timer);

      const body = {
        from: Number(document.getElementById('from').value),
        to: Number(document.getElementById('to').value),
        chunks: Number(document.getElementById('chunks').value),
      };
      const res = await fetch('/api/jobs', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
      });
      const data = await res.json();
      if (!res.ok) {
        document.getElementById('error').textContent = data.error;
        return;
      }
      timer = setInterval(() => poll(data.jobId), 300);
    });
  </script>
</body>
</html>
```

Пересобери и запусти:

```powershell
docker compose up --build --scale worker=3
```

Открой **http://localhost:3000** и нажми «Посчитать».

**✅ Проверка:** таблица заполняется в реальном времени, строки раскрашены в 3 цвета (по числу работников).

---

## 6. Шаг 5: масштабирование (главная демонстрация)

Проведи эксперимент и **запиши результаты в таблицу**, это готовый материал для отчёта.
Параметры каждый раз одинаковые: от 1 до 50 000 000, 50 кусков (на меньших диапазонах всё считается за секунду и разницы почти не видно).

Сервис можно масштабировать **на лету**, не останавливая. Во втором окне PowerShell:

```powershell
docker compose up -d --scale worker=1
```

Нажми «Посчитать», запиши время. Потом:

```powershell
docker compose up -d --scale worker=2
```

```powershell
docker compose up -d --scale worker=4
```

```powershell
docker compose up -d --scale worker=8
```

| Работников | Время, с | Ускорение относительно 1 |
|-----------:|---------:|-------------------------:|
| 1          |          | 1.0×                     |
| 2          |          |                          |
| 4          |          |                          |
| 8          |          |                          |

Посмотреть, какие контейнеры сейчас запущены:

```powershell
docker compose ps
```

> 💡 **Почему ускорение не бесконечное?** Каждый worker — это один поток, который занимает одно ядро
> процессора. Если у компьютера 8 ядер, то 16 worker'ов не будут быстрее 8: им просто не на чем
> одновременно выполняться. Узнать, сколько ядер видит Docker: `docker info` → строка `CPUs`.
> Это хороший пункт для выводов в отчёте.

---

## 7. Эксперименты «пощупать» (очень рекомендую)

### 7.1. Убиваем работника посреди работы

1. Запусти 3 worker'а и большое задание (например, до 100 000 000).
2. Пока считается, посмотри ID контейнеров через `docker compose ps` и убей один:
   ```powershell
   docker kill unix_4-worker-1
   ```
   (имя возьми из вывода `docker compose ps`)
3. Задание всё равно досчитается, и ответ будет правильным. Кусок, который считал убитый worker,
   не был подтверждён (`ack`), поэтому RabbitMQ вернул его в очередь и отдал другому.
4. Вопрос на подумать: поднимет ли `restart: unless-stopped` убитый контейнер обратно?
   Посмотри через `docker compose ps` и разберись, почему так.

### 7.2. Что делает `prefetch(1)`

1. Закомментируй строку `await ch.prefetch(1);` в `worker.js`.
2. Запусти `docker compose up --build --scale worker=1` и отправь задание на 40 кусков.
3. Пока первый worker считает, добавь ещё трёх: `docker compose up -d --scale worker=4`.
4. Новые worker'ы **ничего не получат**: RabbitMQ уже отдал все 40 задач первому worker'у
   авансом, и они висят у него в статусе *Unacked* (видно в веб-панели на странице очереди `tasks`).
5. Верни `prefetch(1)` обратно и повтори: теперь новые worker'ы сразу подхватят работу.

### 7.3. Очередь как буфер

1. Останови всех worker'ов: `docker compose stop worker`.
2. Отправь задание. В веб-панели видно, что в очереди `tasks` скопились сообщения (*Ready*).
3. Запусти worker'ов: `docker compose up -d --scale worker=3`. Они разберут накопившееся.

Вот главная идея брокера: отправитель и получатель не обязаны работать одновременно.

---

## 8. Полезные команды

```powershell
docker compose up --build --scale worker=3     # собрать и запустить (с логами в окне)
```

```powershell
docker compose up -d --build --scale worker=3  # то же, но в фоне
```

```powershell
docker compose logs -f worker                  # логи всех worker'ов
```

```powershell
docker compose logs -f api                     # логи API
```

```powershell
docker compose ps                              # что сейчас запущено
```

```powershell
docker stats                                   # нагрузка на CPU/память по контейнерам (Ctrl+C для выхода)
```

```powershell
docker compose down                            # остановить и удалить контейнеры
```

> Во время эксперимента с масштабированием открой `docker stats` в отдельном окне:
> видно, как каждый worker грузит процессор почти на 100%.

---

## 9. Частые проблемы

| Симптом | Причина и что делать |
|---|---|
| `ACCESS_REFUSED` в логах worker'а | Неверный логин или пароль в `RABBIT_URL`. Если менял пароль после первого запуска: `docker compose down -v` (удалит данные брокера) и запусти заново |
| worker пишет «RabbitMQ недоступен» бесконечно | Проверь, что в `RABBIT_URL` указан хост `rabbitmq` (имя сервиса), а не `localhost` |
| `--scale` ругается на порт | У worker'а в compose не должно быть `ports:` и `container_name:` |
| Изменения в коде не применились | Забыл `--build`: без него Docker запускает старый образ |
| `localhost:3000` не открывается | `docker compose logs api` — скорее всего, ошибка в `index.js` |
| Ускорения нет | Проверь, что кусков больше, чем worker'ов, и что ядер в `docker info` хватает |

---

## 10. Вопросы, которые могут задать на защите

Попробуй сначала ответить сам, потом открой ответ.

<details>
<summary>Какие контейнеры есть в системе и зачем каждый?</summary>

`rabbitmq` — брокер сообщений, хранит очереди `tasks` и `results`. `api` — управляющий сервис:
принимает запросы пользователя, режет работу на задачи, собирает результаты. `worker` — работник,
тиражируемый контейнер: выполняет задачи. Все worker'ы запускаются из одного образа.
</details>

<details>
<summary>Как обеспечивается балансировка нагрузки?</summary>

Все worker'ы подписаны на одну очередь `tasks`. RabbitMQ раздаёт сообщения подписчикам по очереди
(round-robin), и каждое сообщение получает ровно один worker. `prefetch(1)` ограничивает каждого
worker'а одной неподтверждённой задачей, поэтому следующую задачу получает тот, кто освободился.
Это и есть балансировка по фактической загрузке.
</details>

<details>
<summary>Что такое горизонтальное масштабирование и где оно у вас?</summary>

Увеличение производительности за счёт запуска дополнительных одинаковых экземпляров сервиса,
а не за счёт более мощной машины (вертикальное). У нас: `docker compose up --scale worker=N`.
</details>

<details>
<summary>Что будет, если worker упадёт во время выполнения задачи?</summary>

Задача не была подтверждена (`ack`), поэтому при обрыве соединения RabbitMQ вернёт её в очередь
и отдаст другому worker'у. Задача не потеряется. Если worker успел отправить результат,
но не успел сделать `ack`, задача выполнится дважды. На этот случай в API есть защита от дублей
(проверка `chunk.status !== 'done'`).
</details>

<details>
<summary>Зачем брокер, почему бы API не вызывать worker'ов напрямую по HTTP?</summary>

1) API не нужно знать, сколько worker'ов запущено и где они: можно добавлять и убирать их на лету.
2) Если все worker'ы заняты или упали, задачи не теряются, а ждут в очереди.
3) Отправитель не ждёт выполнения (асинхронность).
4) Балансировку делает брокер, не нужно писать её самому.
</details>

<details>
<summary>Можно ли реплицировать API? Что помешает?</summary>

В текущем виде нельзя без доработок: состояние заданий (`jobs`) хранится в памяти одного процесса.
Если API будет два, результат может прийти в одну копию, а пользователь будет спрашивать
другую. Решение: вынести состояние в общее хранилище (Redis или БД) и поставить перед API
балансировщик (например, nginx). Worker'ы же не хранят состояния (stateless), поэтому
масштабируются свободно.
</details>

<details>
<summary>Что значат durable и persistent?</summary>

`durable: true` у очереди означает, что сама очередь переживёт перезапуск RabbitMQ.
`persistent: true` у сообщения означает, что брокер запишет его на диск и сообщение
тоже переживёт перезапуск. Нужно и то, и другое.
</details>

<details>
<summary>Зачем healthcheck и depends_on?</summary>

`depends_on` с `condition: service_healthy` запускает api и worker'ов только после того,
как RabbitMQ реально готов принимать подключения (проверяется командой `rabbitmq-diagnostics ping`).
Без этого контейнеры стартуют одновременно и первые попытки подключения падают.
Дополнительно в коде есть повторные попытки подключения на случай, если брокер перезапустится.
</details>

<details>
<summary>Почему время кусков разное, хотя они одинакового размера?</summary>

Проверка большого числа на простоту дольше: делителей перебирается до √n, а √n растёт.
Поэтому последние куски диапазона считаются дольше первых.
</details>

---

## Идеи, если захочется большего

- Добавить второй тип работника, например «проверка одного большого числа на простоту», со своей очередью.
- Хранить задания в Redis и запустить 2 копии API за nginx.
- Показывать на странице статус «в работе» (worker отправляет сообщение при взятии задачи).
- Заменить перебор на решето Эратосфена и сравнить скорость.
