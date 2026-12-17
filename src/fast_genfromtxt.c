#define _GNU_SOURCE // fallocate
#include "fast_genfromtxt.h"
#include "vector.h"

#include <stdlib.h>
#include <stdio.h>
#include <float.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <assert.h>

#include <omp.h>

#include <unistd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>

#define MAX(A,B) ((A) > (B) ? (A) : (B))
#define MIN(A,B) ((A) < (B) ? (A) : (B))

static inline int64_t* count_displ( int64_t num, int64_t par ) {
    int64_t* count = calloc(2*par, sizeof*count);
    int64_t* displ = count + par;

    for (int64_t p=0; p<par; ++p) count[p] = num/par;
    for (int64_t p=0; p<num%par; ++p) count[p]++;

    for (int64_t p=1; p<par; ++p) displ[p] = displ[p-1]+count[p-1];
    return count;
}

typedef struct {
    char* buf;
    int64_t offset;
    int64_t sz;
} virtual_file_t;

typedef struct {
    char* str;
    int64_t sz;
} virtual_getline_t;

static inline virtual_getline_t virtual_getline( virtual_file_t* file ) {
    virtual_getline_t result = { .str=NULL, .sz=0 };
    if (file->offset >= file->sz) return result;
    // skip leading zeros
    while (file->offset < file->sz && !file->buf[file->offset]) file->offset++;
    result.str = file->buf + file->offset;
    const int64_t n = file->sz - file->offset;
    for (int64_t i=0; i<n; ++i) {
        result.sz++;
        if (result.str[i] == '\n') {
            result.str[i] = '\0';
            break;
        }
    }
    file->offset += result.sz;
    return result;
}

typedef struct {
    int64_t offset;
    int line_continues;
    int buffer_continues;
    int has_number;
} column_t;

static uint64_t space_bits[4] = {4294983168,0,0,0};
static inline uint64_t isspace_custom( unsigned char chr ) {
    return space_bits[chr/64] & (1ULL<<(chr%64));
}

void fast_genfromtxt_register_space_char( unsigned char chr ) {
    space_bits[chr/64] |= (1ULL<<(chr%64));
}

void fast_genfromtxt_unregister_space_char( unsigned char chr ) {
    space_bits[chr/64] &= ~(1ULL<<(chr%64));
}

void fast_genfromtxt_reset_space_chars( void ) {
    uint64_t default_space_bits[4] = {4294983168,0,0,0};
    memcpy( space_bits, default_space_bits, sizeof(default_space_bits) );
}

#ifndef NNUMBER_MAX
#define NNUMBER_MAX 64
#endif

static inline column_t get_column( char* restrict buffer, int64_t offset, int64_t size, char* restrict number ) {
    column_t result = {.offset=offset, .line_continues=1, .buffer_continues=1, .has_number=0};

    while (result.offset < size && isspace_custom(buffer[result.offset]))
        result.offset++;

    int nnumber = 0;
    int iscomment = 0;
    while (result.offset < size && !isspace_custom(buffer[result.offset])) {
        char tmp = buffer[result.offset++];
        number[nnumber++] = tmp;
        if (nnumber >= NNUMBER_MAX)
            break;
        if (tmp == '#') {
            iscomment = 1;
            nnumber--;
            break;
        }
    }
    result.has_number = (nnumber > 0);
    if (nnumber==NNUMBER_MAX)
        number[NNUMBER_MAX-1] = '\0';
    else
        number[nnumber++] = '\0';

    if (iscomment) {
        while (result.offset < size && buffer[result.offset] != '\n')
            result.offset++;
        result.line_continues = 0;
    } else {
        while (result.offset < size && isspace_custom(buffer[result.offset])) {
            if (buffer[result.offset++] == '\n') {
                result.line_continues = 0;
                break;
            }
        }
    }
    result.buffer_continues = (result.offset < size);
    // the end of the buffer also ends the line (no trailing newline)
    if (!result.buffer_continues) result.line_continues = 0;

    return result;
}

#ifdef USE_DOUBLE_CONVERSION
#include "double_conversion_wrap.h"
#endif

double* fast_genfromtxt_mmap( const char* fname, int64_t* nrow, int64_t* ncol,
        int nthr, int copy ) {
    if (nthr <= 0) nthr = omp_get_max_threads();

    // have this here to return it on error
    *nrow = *ncol = -1;

    int fd = open(fname, O_RDONLY);
    char* bytes = NULL;
    int64_t nbytes = 0;
    int64_t* count = NULL;
    double** results = NULL;
    double* result = NULL;
    int64_t result_sz = 0;

    if (fd <= 0) goto mclean;

    struct stat finfo = {0};
    fstat(fd, &finfo);
    nbytes = finfo.st_size;
    if (!copy) {
        if ((bytes = mmap(NULL, nbytes, PROT_READ, MAP_PRIVATE, fd, 0)) == MAP_FAILED) {
            close(fd);
            goto mclean;
        }
        close(fd);
    } else {
        // empty files are an error, as they are for mmap
        if (nbytes == 0 || !(bytes = malloc(nbytes))) {
            close(fd);
            goto mclean;
        }
        char* buf = bytes;
        ssize_t remaining = nbytes;
        while (remaining > 0) {
            ssize_t r = read(fd, buf, remaining);
            if (r == -1 && errno == EINTR) continue;
            if (r <= 0) {
                // the file may have been truncated since the fstat
                if (r == 0) nbytes -= remaining;
                else nbytes = 0;
                break;
            }
            remaining -= r;
            buf += r;
        }
        close(fd);
        if (nbytes == 0) goto mclean;
    }

    int nthr_prev = nthr;
    while (nthr > 0) {
        if (nbytes / nthr < 128) nthr--;
        else break;
    }
    nthr = MAX(nthr, 1);
    if (nthr < nthr_prev) fprintf( stderr, "limit nthr=%i (few bytes)\n", nthr );

    count = count_displ(nbytes, nthr);
    int64_t* displ = count+nthr;

    // find closest (to left) newline and update corresponding displacement
    #pragma omp parallel for num_threads(nthr)
    for (int t=0; t<nthr; ++t) {
        while (displ[t] > 0) {
            if (bytes[--displ[t]] == '\n') {
                displ[t]++;
                break;
            }
        }
    }

    // update counts
    for (int t=0; t<nthr; ++t) count[t] = (t==(nthr-1) ? nbytes : displ[t+1]) - displ[t];

    results = calloc( nthr, sizeof*results );
    int64_t nrow_found = 0;
    // get the data on each thread
    #pragma omp parallel num_threads(nthr)
    {
        #ifdef USE_DOUBLE_CONVERSION
        void* dchandle = dcwrap_init();
        #endif
        int t = omp_get_thread_num();
        char* buf = bytes + displ[t];
        int64_t offset = 0;
        column_t col = {.buffer_continues=1};
        char num[NNUMBER_MAX] = {0};
        ptrvec_reserve( results[t], nbytes/nthr/8 );

        int64_t my_ncol = 0, my_nrow = 0, my_ncol_min = INT64_MAX, my_ncol_max = INT64_MIN;
        while (col.buffer_continues) {
            col = get_column(buf, offset, count[t], num);
            if (col.has_number) {
                if (col.line_continues) {
                    my_ncol++;
                } else {
                    my_ncol_max = MAX(my_ncol_max,my_ncol);
                    my_ncol_min = MIN(my_ncol_min,my_ncol);
                    my_ncol = 0;
                    my_nrow++;
                }
                #ifdef USE_DOUBLE_CONVERSION
                double dnum = dcwrap_run( dchandle, num, sizeof num );
                #else
                double dnum = atof(num);
                #endif
                ptrvec_push( results[t], dnum );
            } else if (my_ncol != 0) {
                my_nrow++;
                my_ncol--;
                my_ncol_max = MAX(my_ncol_max,my_ncol);
                my_ncol_min = MIN(my_ncol_min,my_ncol);
                my_ncol = 0;
            }
            offset = col.offset;
        }
        if (t != 0) ptrvec_shrink( results[t] );

        #ifdef USE_DOUBLE_CONVERSION
        dcwrap_free(dchandle);
        #endif

        if (my_ncol_min != my_ncol_max) {
            ptrvec_resize( results[t], 0 );
            if (my_nrow != 0) fprintf( stderr, "error (thr#%i): #cols=%li..%li. skipping %li rows.\n",
                                       t, my_ncol_min, my_ncol_max, my_nrow );
            my_nrow = 0;
        }

        // here the output begins
        #pragma omp atomic
        nrow_found += my_nrow;

        #pragma omp barrier
        {}
        #pragma omp single
        {
            // size from the parsed data: rows*cols is too small if the last
            // line lacks a newline or this thread did not find any rows
            for (int o=0; o<nthr; ++o) result_sz += ptrvec_sz(results[o]);
            result = malloc(result_sz * sizeof*result);
            double* dest = result;
            for (int o=0; o<nthr; ++o) {
                memcpy(dest, results[o], sizeof(double)*ptrvec_sz(results[o]));
                dest += ptrvec_sz(results[o]);
                ptrvec_free(results[o]);
            }
        }
    }

    *nrow = nrow_found;
    if (nrow_found == 0)
        *ncol = 0;
    else
        *ncol = result_sz / nrow_found;
mclean:
    if (!copy) {
        if (bytes != MAP_FAILED && bytes) munmap(bytes, nbytes);
    } else {
        free(bytes);
    }
    free(count);
    free(results);
    return result; // should be NULL on error
}

static inline int fast_isnan( const double x ) {
    const union { uint64_t bits; double f; } u = { .f = x };
    return (u.bits & 0x7ff8000000000000ULL) == 0x7ff8000000000000ULL;
}

static inline int fast_isinf( const double x ) {
    const union { uint64_t bits; double f; } u = { .f = x };
    return (u.bits & 0x7fffffffffffffffULL) == 0x7ff0000000000000ULL;
}

static inline void fast_dtoa_20p12e(double x, char* out) {
    if (fast_isnan(x)) { memcpy(out, "                 nan", 20); return; }
    if (x == 0.0)      { memcpy(out, "  0.000000000000e+00", 20); return; }
    if (fast_isinf(x)) { memcpy(out, x < 0 ? "                -inf" :
                                             "                 inf", 20); return; }

    char buf[32] = {0};
    char* p = buf;

    if (x < 0) {
        *p++ = '-';
        x = -x;
    }
    int exp10 = (int)floor(log10(x));
    double m = x / pow(10.0, exp10);
    if (m >= 10.0) {
        m *= 0.1;
        exp10++;
    }
    if (m < 1.0) {
        m *= 10.0;
        exp10--;
    }
    uint64_t digits = (uint64_t)(m * 1e12 + .5);
    if (digits >= 10000000000000ULL) { digits /= 10; exp10++; } // m rounded up to 10

    *p++ = '0' + (digits / 1000000000000ULL);
    *p++ = '.';

    uint64_t frac = digits % 1000000000000ULL;
    uint64_t div  = 100000000000ULL;

    for (int i = 0; i < 12; i++) {
        *p++ = '0' + (frac / div);
        frac %= div;
        div /= 10;
    }

    *p++ = 'e';
    *p++ = (exp10 < 0) ? '-' : '+';

    if (exp10 < 0) exp10 = -exp10;

    if (exp10 < 10) {
        *p++ = '0';
        *p++ = '0' + exp10;
    } else if (exp10 < 100) {
        *p++ = '0' + exp10 / 10;
        *p++ = '0' + exp10 % 10;
    } else {
        *p++ = '0' + exp10 / 100;
        *p++ = '0' + (exp10 / 10) % 10;
        *p++ = '0' + exp10 % 10;
    }
    *p = 0;

    int len = p - buf;
    int width = 20;
    int pad = width - len;

    while (pad-- > 0) *out++ = ' ';

    for (char *q = buf; q < p; q++)
        *out++ = *q;
}

void fast_genfromtxt_free( double* fg_buf ) { free(fg_buf); }

void fast_savetxt_mmap( const char* fname, const double* data, int64_t nrow,
        int64_t ncol, const char* header, int nthr, int copy ) {
    if (nthr <= 0) nthr = omp_get_max_threads();

    // each number takes 21 characters (including the separator), i.e., the file
    // size and the position of each number are known in advance
    const int64_t header_sz = header ? strlen(header)+1 : 0,
                  row_sz = 21*ncol,
                  nbytes = header_sz + nrow*row_sz;

    int fd = open(fname, O_RDWR|O_CREAT|O_TRUNC, 0666);
    if (fd < 0) goto error;
    if (nbytes == 0) { close(fd); return; }

    // reserve the space so that a full disk is an error here instead of a
    // SIGBUS below. not all file systems support this.
    if (fallocate(fd, 0, 0, nbytes) && (errno != EOPNOTSUPP || ftruncate(fd, nbytes))) goto error;
    char* bytes = NULL;
    if (!copy) {
        bytes = mmap(NULL, nbytes, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
        if (bytes == MAP_FAILED) goto error;
        close(fd);
    } else {
        bytes = malloc(nbytes);
        if (!bytes) goto error;
    }

    if (header) {
        memcpy(bytes, header, header_sz-1);
        bytes[header_sz-1] = '\n';
    }
    #pragma omp parallel for num_threads(nthr)
    for (int64_t r=0; r<nrow; ++r) {
        char* colbuf = bytes + header_sz + r*row_sz;
        for (int64_t c=0; c<ncol; ++c, colbuf+=21) {
            fast_dtoa_20p12e(data[r*ncol+c], colbuf);
            colbuf[20] = (c==ncol-1) ? '\n' : ' ';
        }
    }

    if (!copy) {
        munmap(bytes, nbytes);
    } else {
        char* buf = bytes;
        ssize_t remaining = nbytes;
        while (remaining > 0) {
            ssize_t r = write(fd, buf, remaining);
            if (r == -1 && errno == EINTR) continue;
            if (r == -1) break;
            remaining -= r;
            buf += r;
        }
        free(bytes);
        if (remaining > 0) goto error;
        // some file systems report write errors only on close
        int closed = close(fd);
        fd = -1;
        if (closed == -1) goto error;
    }
    return;
error:
    fprintf( stderr, "error: cannot write '%s': %s\n", fname, strerror(errno) );
    if (fd >= 0) close(fd);
}

#ifndef SKIP_MAIN_COMPILATION
#include <time.h>
static inline double wtime( void ) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1.e+9;
}
int main() {
    int64_t nrow, ncol;
    double* ary;
    double tick, tock;

    /*
    int64_t nrow_write = 10000,
            ncol_write = 4000;
    FILE* rf = fopen( "RAND.dat", "w");
    fprintf( rf, "# header\n" );
    for (int i=0; i<nrow_write; ++i) {
        for (int j=0; j<ncol_write; ++j) {
            char endchar = ' ';
            if (j == ncol_write-1 && i != nrow_write-1)
                endchar = '\n';
            fprintf( rf, "%.5e%c", (double)rand()/(double)RAND_MAX, endchar );
            if (j == ncol_write-1 && i == nrow_write-1)
                fprintf( rf, " # comment\n" );
        }
    }
    fclose( rf );
    */

    tick = wtime();
    ary = fast_genfromtxt_mmap( "RAND.dat", &nrow, &ncol, 1, 0 );
    free( ary );
    tock = wtime();
    printf( "ser: %.2f (%li×%li)\n", tock-tick, nrow, ncol );

    tick = wtime();
    ary = fast_genfromtxt_mmap( "RAND.dat", &nrow, &ncol, -1, 0 );
    free( ary );
    tock = wtime();
    printf( "map: %.2f (%li×%li)\n", tock-tick, nrow, ncol );
}
#endif // SKIP_MAIN_COMPILATION
