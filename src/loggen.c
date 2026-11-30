#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static const char *SAMPLE_IPS[] = {
    "192.168.10.24", "192.168.10.25", "10.0.0.4", "10.0.0.17",
    "172.16.5.88", "203.0.113.19", "198.51.100.42", "192.0.2.77",
    "192.168.10.105", "10.0.1.33", "172.16.9.12", "203.0.113.99"
};

static const char *SAMPLE_METHODS[] = {
    "GET", "GET", "GET", "POST", "PUT", "DELETE"
};

static const char *SAMPLE_URLS[] = {
    "/", "/index.html", "/api/notas?id=42", "/api/v1/users?page=2",
    "/api/v1/orders", "/api/v1/reports/heavy", "/login",
    "/logout", "/static/app.js", "/static/styles.css",
    "/health", "/api/v1/search?q=logpulse"
};

static const int SAMPLE_STATUSES[] = {
    200, 200, 200, 200, 201, 204,
    301, 302, 304,
    400, 401, 403, 404,
    500, 502, 503
};

static void usage(const char *prog) {
    fprintf(stderr,
            "Uso: %s [-n LINEAS] [-o ARCHIVO] [-r LINEAS_POR_SEG] [--rotar] [-m PCT_MALF] [ARCHIVO]\n"
            "  -n LINEAS            Numero de lineas a generar (defecto 10000; 0 = infinito con -r)\n"
            "  -o ARCHIVO           Archivo de salida (defecto stdout)\n"
            "  -r LINEAS_POR_SEG    Tasa de escritura en lineas/seg para modo en vivo (defecto 0 = sin limite)\n"
            "  --rotar              Rota el archivo (renombra a .1 y crea uno nuevo con nuevo inodo)\n"
            "  -m PCT_MALF          Porcentaje aproximado de lineas malformadas 0..100 (defecto 2)\n"
            "  -s SEMILLA           Semilla numerica fija para generacion reproducible\n"
            "  -h                   Mostrar esta ayuda\n",
            prog);
}

static int rotate_file(const char *path) {
    char rotated[512];
    int n = snprintf(rotated, sizeof(rotated), "%s.1", path);
    if (n < 0 || (size_t)n >= sizeof(rotated)) {
        fprintf(stderr, "Error: ruta demasiado larga para rotar: %s\n", path);
        return -1;
    }

    if (rename(path, rotated) != 0 && errno != ENOENT) {
        perror("rename");
        return -1;
    }

    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
        perror("open");
        return -1;
    }
    close(fd);
    return 0;
}

static void format_now_ts(char *buf, size_t cap) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    strftime(buf, cap, "%d/%b/%Y:%H:%M:%S %z", &tm_now);
}

int main(int argc, char **argv) {
    long num_lines = 10000;
    int num_lines_set = 0;
    const char *out_path = NULL;
    double rate_lps = 0.0;
    int do_rotate = 0;
    long bad_pct = 2;
    unsigned int seed = 0;
    int seed_set = 0;
    char *endptr = NULL;

    static struct option long_opts[] = {
        {"rotar", no_argument, NULL, 'R'},
        {"help",  no_argument, NULL, 'h'},
        {NULL,    0,           NULL,  0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "n:o:r:m:s:h", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'n':
                errno = 0;
                num_lines = strtol(optarg, &endptr, 10);
                if (errno != 0 || endptr == optarg || *endptr != '\0' || num_lines < 0) {
                    fprintf(stderr, "Error: -n requiere un entero no negativo.\n");
                    return 1;
                }
                num_lines_set = 1;
                break;
            case 'o':
                out_path = optarg;
                break;
            case 'r':
                errno = 0;
                rate_lps = strtod(optarg, &endptr);
                if (errno != 0 || endptr == optarg || *endptr != '\0' || rate_lps < 0.0) {
                    fprintf(stderr, "Error: -r requiere un numero no negativo.\n");
                    return 1;
                }
                break;
            case 'R':
                do_rotate = 1;
                break;
            case 'm':
                errno = 0;
                bad_pct = strtol(optarg, &endptr, 10);
                if (errno != 0 || endptr == optarg || *endptr != '\0' || bad_pct < 0 || bad_pct > 100) {
                    fprintf(stderr, "Error: -m requiere un porcentaje entre 0 y 100.\n");
                    return 1;
                }
                break;
            case 's': {
                errno = 0;
                unsigned long s = strtoul(optarg, &endptr, 10);
                if (errno != 0 || endptr == optarg || *endptr != '\0') {
                    fprintf(stderr, "Error: -s requiere un entero positivo.\n");
                    return 1;
                }
                seed = (unsigned int)s;
                seed_set = 1;
                break;
            }
            case 'h':
                usage(argv[0]);
                return 0;
            default:
                usage(argv[0]);
                return 1;
        }
    }

    if (!out_path && optind < argc) {
        out_path = argv[optind];
    }

    /* Standalone rotation command: ./loggen --rotar [-o] archivo.log */
    if (do_rotate && !num_lines_set && rate_lps <= 0.0) {
        if (!out_path) {
            fprintf(stderr, "Error: --rotar requiere especificar un archivo (-o ARCHIVO o argumento).\n");
            return 1;
        }
        if (rotate_file(out_path) != 0) {
            return 1;
        }
        fprintf(stderr, "Archivo '%s' rotado a '%s.1' y recreado.\n", out_path, out_path);
        return 0;
    }

    /* If -r is specified without -n, stream indefinitely until Ctrl+C */
    if (rate_lps > 0.0 && !num_lines_set) {
        num_lines = 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    FILE *fp = stdout;
    ino_t cur_ino = 0;
    dev_t cur_dev = 0;
    if (out_path) {
        fp = fopen(out_path, rate_lps > 0.0 ? "a" : "w");
        if (!fp) {
            perror("fopen");
            return 1;
        }
        struct stat st;
        if (fstat(fileno(fp), &st) == 0) {
            cur_ino = st.st_ino;
            cur_dev = st.st_dev;
        }
    }

    if (!seed_set) {
        seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
    }
    size_t n_ips = sizeof(SAMPLE_IPS) / sizeof(SAMPLE_IPS[0]);
    size_t n_methods = sizeof(SAMPLE_METHODS) / sizeof(SAMPLE_METHODS[0]);
    size_t n_urls = sizeof(SAMPLE_URLS) / sizeof(SAMPLE_URLS[0]);
    size_t n_statuses = sizeof(SAMPLE_STATUSES) / sizeof(SAMPLE_STATUSES[0]);

    char ts[64];
    format_now_ts(ts, sizeof(ts));

    long rotate_every = 0;
    if (do_rotate && out_path) {
        if (num_lines > 0) {
            rotate_every = num_lines / 2;
            if (rotate_every < 1) rotate_every = 1;
        } else {
            rotate_every = (rate_lps > 0.0) ? (long)(rate_lps * 5.0) : 500;
            if (rotate_every < 10) rotate_every = 10;
        }
    }

    long interval_ns = 0;
    if (rate_lps > 0.0) {
        double ns = 1e9 / rate_lps;
        if (ns < 1.0) ns = 1.0;
        interval_ns = (long)ns;
    }

    for (long i = 0; !g_stop && (num_lines == 0 || i < num_lines); ++i) {
        /* Refresh timestamp periodically for performance */
        if (rate_lps > 0.0 || (i % 1000 == 0)) {
            format_now_ts(ts, sizeof(ts));
        }

        /* Auto-rotate if --rotar was combined with streaming/generation */
        if (rotate_every > 0 && i > 0 && (i % rotate_every == 0) && out_path) {
            fflush(fp);
            fclose(fp);
            if (rotate_file(out_path) != 0) {
                return 1;
            }
            fp = fopen(out_path, "a");
            if (!fp) {
                perror("fopen");
                return 1;
            }
            struct stat st;
            if (fstat(fileno(fp), &st) == 0) {
                cur_ino = st.st_ino;
                cur_dev = st.st_dev;
            }
        }

        /* In live streaming mode, follow external rotation (e.g. another terminal ran loggen --rotar) */
        if (rate_lps > 0.0 && out_path && (i % 5 == 0)) {
            struct stat path_st;
            if (stat(out_path, &path_st) == 0 &&
                (path_st.st_ino != cur_ino || path_st.st_dev != cur_dev)) {
                fflush(fp);
                fclose(fp);
                fp = fopen(out_path, "a");
                if (!fp) {
                    perror("fopen");
                    return 1;
                }
                if (fstat(fileno(fp), &path_st) == 0) {
                    cur_ino = path_st.st_ino;
                    cur_dev = path_st.st_dev;
                }
            }
        }

        if ((long)(rand_r(&seed) % 100) < bad_pct) {
            fprintf(fp, "MALFORMED_LOG_LINE #%ld missing fields\n", i);
        } else {
            const char *ip = SAMPLE_IPS[rand_r(&seed) % n_ips];
            const char *method = SAMPLE_METHODS[rand_r(&seed) % n_methods];
            size_t url_idx = (size_t)(rand_r(&seed) % n_urls);
            const char *url = SAMPLE_URLS[url_idx];
            int status = SAMPLE_STATUSES[rand_r(&seed) % n_statuses];
            unsigned long bytes = 128UL + (unsigned long)(rand_r(&seed) % 32768);

            /* Response time in seconds (like Nginx $request_time, e.g. 0.084) */
            double resp_s = 0.001 + (double)(rand_r(&seed) % 150) / 1000.0;
            if (url_idx == 5 || url_idx == 11) {
                resp_s += 0.250 + (double)(rand_r(&seed) % 800) / 1000.0;
            }

            /* ~1% of valid lines omit response time to test optional field handling */
            if ((rand_r(&seed) % 100) == 0) {
                fprintf(fp,
                        "%s - - [%s] \"%s %s HTTP/1.1\" %d %lu \"-\" \"Mozilla/5.0\"\n",
                        ip, ts, method, url, status, bytes);
            } else {
                fprintf(fp,
                        "%s - - [%s] \"%s %s HTTP/1.1\" %d %lu \"-\" \"Mozilla/5.0\" %.3f\n",
                        ip, ts, method, url, status, bytes, resp_s);
            }
        }

        if (rate_lps > 0.0) {
            fflush(fp);
            struct timespec slp;
            slp.tv_sec = interval_ns / 1000000000L;
            slp.tv_nsec = interval_ns % 1000000000L;
            nanosleep(&slp, NULL);
        }
    }

    if (out_path) {
        fclose(fp);
    } else {
        fflush(fp);
    }
    return 0;
}
