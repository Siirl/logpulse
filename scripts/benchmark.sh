#!/usr/bin/env bash
set -euo pipefail

LOG_FILE="${1:-test_1m.log}"
OUT_CSV="benchmark_results.csv"

if [ ! -x "./logpulse" ] || [ ! -x "./loggen" ]; then
    echo "Compilando binarios..."
    make all
fi

if [ ! -f "$LOG_FILE" ]; then
    echo "Generando $LOG_FILE (1 000 000 lineas)..."
    ./loggen -n 1000000 -o "$LOG_FILE"
fi

CORES=$(nproc 2>/dev/null || echo "desconocido")
echo "Nucleos de CPU detectados: $CORES"
echo "Archivo de prueba: $LOG_FILE ($(wc -l < "$LOG_FILE") lineas)"
echo ""

echo "experimento,metodo,hilos,tiempo_s,lineas_por_s,vm_rss_kb,minflt,majflt" > "$OUT_CSV"

run_case() {
    local exp="$1"
    local method="$2"
    local threads="$3"
    local extra_flag="$4"

    local output
    if [ -n "$extra_flag" ]; then
        output=$(./logpulse -m lote -t "$threads" "$extra_flag" -b "$LOG_FILE")
    else
        output=$(./logpulse -m lote -t "$threads" -b "$LOG_FILE")
    fi

    local elapsed lps rss minflt majflt
    elapsed=$(echo "$output" | awk '/Tiempo total:/ {print $3}')
    lps=$(echo "$output" | awk '/Rendimiento:/ {print $7}')
    rss=$(echo "$output" | sed -n 's/.*total=\([0-9]*\) KB.*/\1/p')
    minflt=$(echo "$output" | sed -n 's/.*minflt=\([0-9]*\).*/\1/p')
    majflt=$(echo "$output" | sed -n 's/.*majflt=\([0-9]*\).*/\1/p')

    printf "%-14s | %-6s | t=%-2s | %8ss | %12s l/s | VmRSS=%7s KB | minflt=%-7s majflt=%-4s\n" \
        "$exp" "$method" "$threads" "$elapsed" "$lps" "$rss" "$minflt" "$majflt"
    echo "${exp},${method},${threads},${elapsed},${lps},${rss},${minflt},${majflt}" >> "$OUT_CSV"
}

echo "=== 1. Comparativa mmap() vs read() (4 hilos) ==="
run_case "io_compare" "mmap" 4 ""
run_case "io_compare" "read" 4 "-r"

echo ""
echo "=== 2. Escalabilidad por numero de hilos parseadores (mmap) ==="
for t in 1 2 4 8; do
    run_case "threads" "mmap" "$t" ""
done

echo ""
echo "Resultados guardados en $OUT_CSV"
