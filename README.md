# LogPulse

Analizador concurrente de logs de servidor web (formato combinado de Apache/Nginx con tiempo de respuesta en segundos) en **C11** sobre Linux, con arquitectura **Coordinador / Trabajadores**, IPC mediante **memoria compartida POSIX + semáforos** y **tuberías (`pipe`)**, lectura en modo lote con **`mmap()`/`madvise()`** (y comparativa con **`read()`**), modo en vivo con **`inotify` y detección de rotación por cambio de inodo**, manejo de señales (`sigaction`) e interfaz en terminal con **`ncurses`**.

## Integrantes

* **Juan Pablo Vergara Pinillos**
* **Cristian Andrés Olivero Garzón**
* **Andrés Rueda**

## Arquitectura

* **Proceso Coordinador (`src/coordinator.c`):**
  * Crea el segmento de memoria compartida en `/dev/shm` (`shm_open`, `ftruncate`, `mmap`) protegido con semáforos POSIX (`sem_init` con `pshared = 1`).
  * Lanza un proceso trabajador por archivo mediante `fork()` y nunca lee los archivos de log directamente.
  * Mantiene un **hilo de estado** dedicado a leer las tuberías (`pipe`) de los trabajadores usando `poll()`.
  * Captura `SIGINT`, `SIGTERM` y `SIGCHLD` con `sigaction()` (patrón *self-pipe*) para detectar caídas inesperadas (como `kill -9`) en tiempo real y ejecutar un cierre limpio sin procesos zombis ni fugas en `/dev/shm`.
* **Procesos Trabajadores (`src/worker.c`, `src/parser.c`):**
  * Cada trabajador ejecuta un **hilo lector**, un **búfer circular acotado** (`pthread_mutex_t` y `pthread_cond_t`), un pool de `N` **hilos parseadores** con terminación ordenada por píldora venenosa y un **hilo publicador** que actualiza periódicamente la memoria compartida (incluyendo `VmRSS` de `/proc/self/status` y fallos de página de `getrusage()`).
  * **Modo `lote`:** mapea el archivo completo con `mmap()` + `madvise(MADV_SEQUENTIAL)` + `munmap()`. También soporta `-r` para usar `read()` con búfer de 64 KB y comparar rendimiento y fallos de página.
  * **Modo `vivo`:** usa `inotify_init1()` y `inotify_add_watch()` sobre el archivo y su directorio padre con `open()`, `lseek()` y `fstat()`/`stat()` para procesar solo lo nuevo y detectar rotación de logs (cambio de inodo o truncamiento) sin perder ni duplicar líneas.
* **Interfaz `ncurses` (`src/ui.c`):**
  * Hilo dedicado con lectura de teclado no bloqueante (`nodelay` + `poll()`), soporte de redimensionado (`SIGWINCH` / `KEY_RESIZE`), refresco al menos una vez por segundo, visualización de `VmRSS` y fallos de página, y exportación consolidada a CSV.

## Requisitos e instalación (Ubuntu / Debian)

```bash
sudo apt update
sudo apt install -y build-essential libncurses-dev valgrind
```

## Compilación

```bash
make clean && make
```

Compila sin advertencias con `-std=c11 -O2 -Wall -Wextra -pthread` enlazando `-lncurses -lrt`, generando `./logpulse` y `./loggen`.

Otros objetivos del `Makefile`:
* `make gen`: genera el archivo de prueba `test_1m.log` con 1 000 000 de líneas usando `./loggen`.
* `make run`: compila y ejecuta `./logpulse -m lote -t 4 test_1m.log`.
* `make bench`: ejecuta el script de mediciones (`scripts/benchmark.sh`).
* `make tsan`: compila con `-fsanitize=thread`.
* `make debug`: compila con símbolos de depuración (`-g -O0`) para Valgrind.

## Uso

### 1. Generar logs sintéticos (`loggen`)

Generar un log grande para modo lote (1 000 000 de líneas):

```bash
make gen
# o manualmente:
```bash
make gen
# o manualmente (con semilla fija -s para pruebas reproducibles):
./loggen -n 1000000 -s 42 -o test_1m.log
```

Simular tráfico en tiempo real (modo `vivo`, ej. 100 líneas por segundo):

```bash
./loggen -r 100 -o vivo.log
```

Rotar el archivo mientras `loggen` y `logpulse` están corriendo (en otra terminal):

```bash
./loggen --rotar -o vivo.log
```

### 2. Ejecutar `logpulse`

```bash
./logpulse [-m lote|vivo] [-t N] [-r] [-b] archivo1 [archivo2 ...]
```

* `-m lote|vivo`: modo de lectura (`lote` por defecto).
* `-t N`: número de hilos parseadores por trabajador (`1` a `16`, por defecto `4`).
* `-r`: usar `read()` con búfer en modo `lote` en lugar de `mmap()` (para comparativa experimental).
* `-b`: salida en texto plano sin `ncurses` (útil para scripts de medición y pruebas automatizadas).

Ejemplos:

```bash
# Modo lote sobre 1 millón de líneas
./logpulse -m lote -t 4 test_1m.log

# Modo en vivo siguiendo un archivo con rotación
./logpulse -m vivo -t 4 vivo.log
```

### Controles en la interfaz `ncurses`

* `q`: iniciar cierre limpio del coordinador y todos los trabajadores.
* `p`: pausar o reanudar el procesamiento y refresco de métricas.
* `e`: exportar las métricas consolidadas actuales a `metricas_logpulse.csv`.

## Mediciones y verificación de calidad

```bash
# Comparativa mmap() vs read() y escalabilidad 1, 2, 4, 8 hilos
make bench

# Verificación sin fugas de memoria (Valgrind)
make debug
valgrind --leak-check=full --show-leak-kinds=all ./logpulse -m lote -t 4 -b test_1m.log

# Verificación sin condiciones de carrera (ThreadSanitizer)
make tsan
./logpulse -m lote -t 4 -b test_1m.log
# Prueba de tolerancia a fallos (en otra terminal mientras corre modo vivo)
kill -9 <PID_TRABAJADOR>
```

## Extensiones implementadas

* Ninguna extensión opcional de la sección 5 implementada por el momento (enfoque completo en el núcleo obligatorio).

## Limitaciones conocidas

* El número máximo de archivos simultáneos (trabajadores) está acotado a `32` (`LP_MAX_WORKERS` en `src/shm_ipc.h`).
* Al consolidar múltiples trabajadores, el coordinador fusiona los Top 10 locales publicados por cada trabajador en memoria compartida; en escenarios con distribuciones muy dispersas entre muchos archivos, una IP o URL que esté fuera del Top 10 en cada archivo individual podría no aparecer en el Top 10 global.
* Si un trabajador recibe `kill -9` en el instante exacto en que mantiene adquirido el semáforo de su ranura en memoria compartida, el semáforo POSIX anónimo no se libera automáticamente (limitación inherente a `sem_t` frente a terminación abrupta por `SIGKILL`).
