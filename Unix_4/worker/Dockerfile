FROM node:24-alpine

WORKDIR /app

# Сначала копируем только package.json и ставим зависимости.
# Docker кэширует этот слой: если код поменялся, а зависимости нет,
# npm install при пересборке заново не запустится.
COPY package.json ./
RUN npm install --omit=dev

COPY worker.js ./

CMD ["node", "worker.js"]
