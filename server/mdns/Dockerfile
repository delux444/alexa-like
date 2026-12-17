FROM python:3.13-slim
RUN apt-get update && apt-get upgrade -y && pip install --no-cache-dir zeroconf
COPY mdns.py .
CMD ["python", "-u", "mdns.py"]
