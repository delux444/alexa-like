FROM python:3.13-slim

RUN apt-get update && apt-get install -y --no-install-recommends tzdata \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
RUN pip install --no-cache-dir websockets httpx aiomqtt

COPY server.py prompts.py ./
ENV PYTHONUNBUFFERED=1

CMD ["python", "server.py"]