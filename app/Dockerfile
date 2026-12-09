FROM python:3.11-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1

WORKDIR /app

# The service uses only the Python standard library; no pip install required.
COPY solver.py main.py ./

EXPOSE 8000

CMD ["python", "main.py"]
