#pragma once

#include <stdint.h>

double* fast_genfromtxt_mmap( const char* fname, int64_t* nrow, int64_t* ncol,
        int nthr, int copy );
void fast_genfromtxt_free( double* fg_buf );

void fast_savetxt_mmap( const char* fname, const double* data, int64_t nrow,
        int64_t ncol, const char* header, int nthr, int copy );

void fast_genfromtxt_unregister_space_char( unsigned char chr );
void fast_genfromtxt_register_space_char( unsigned char chr );
void fast_genfromtxt_reset_space_chars( void );
