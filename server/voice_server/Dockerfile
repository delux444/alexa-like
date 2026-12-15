FROM python:3.13-slim

# tzdata: so datetime.now() (date/time in the chat prompt, logs) uses TZ, not UTC
RUN apt-get update \
    && apt-get upgrade -y \
    && apt-get install -y --no-install-recommends tzdata \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt

COPY server.py .

# logs straight to `docker logs`, no buffering
ENV PYTHONUNBUFFERED=1

EXPOSE 8765

CMD ["python", "server.py"]