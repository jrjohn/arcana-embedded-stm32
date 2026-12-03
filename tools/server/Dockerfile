FROM python:3.15-slim
WORKDIR /app
RUN pip install --no-cache-dir flask pymysql bcrypt
COPY registration_api.py .
RUN useradd -u 10001 -U -M app
USER 10001
EXPOSE 8080
CMD ["python3", "registration_api.py", "--port", "8080"]
