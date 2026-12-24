FROM python:3.12-slim

WORKDIR /app

COPY server/ ./server/
COPY ps5-payload/build/ ./ps5-payload/build/

ENV LOCALESHOP_HOST=0.0.0.0
ENV LOCALESHOP_PORT=8095
ENV LOCALESHOP_CONFIG=/config/config.json
ENV LOCALESHOP_DIRS=/pkgs

VOLUME ["/pkgs", "/config"]
EXPOSE 8095

CMD ["python3", "-u", "/app/server/server.py"]
