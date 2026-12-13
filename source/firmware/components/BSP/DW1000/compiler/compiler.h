/*! ----------------------------------------------------------------------------
 * @file	compiler.h
 * @brief   Compiler specific definitions for ESP32
 *
 * @attention
 *
 * Copyright 2015 (c) DecaWave Ltd, Dublin, Ireland.
 *
 * All rights reserved.
 *
 * @author DecaWave
 * 
 * Modified for ESP32 platform
 */

#ifndef COMPILER_H_
#define COMPILER_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <assert.h>
#include <stdbool.h>

#ifndef CLOCKS_PER_SEC
#define CLOCKS_PER_SEC	1000
#endif

#ifndef TRUE
	#define TRUE 		true
#endif
#ifndef FALSE
	#define FALSE		false
#endif

#ifndef __align4
	#define __align4            __attribute__((aligned (4)))
#endif
#ifndef __weak
	#define __weak              __attribute__((weak))
#endif
#ifndef __always_inline
	#define __always_inline     __attribute__((always_inline))
#endif

/* ESP32 specific: __INLINE is not defined by default */
#ifndef __INLINE
    #define __INLINE            static inline
#endif

#ifdef __cplusplus
}
#endif

#endif /* COMPILER_H_ */
