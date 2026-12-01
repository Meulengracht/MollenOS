/**
 * Copyright 2011, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */
#ifndef __STDC_CRTDEF__
#define __STDC_CRTDEF__

#ifdef _USE_32BIT_TIME_T
#ifdef __VALI64
#error You cannot use 32-bit time_t (_USE_32BIT_TIME_T) with __VALI64
#undef _USE_32BIT_TIME_T
#endif
#else
#if defined(_INTEGRAL_MAX_BITS) && _INTEGRAL_MAX_BITS < 64
#define _USE_32BIT_TIME_T
#endif
#endif

// default to c11 if not set (usually not in c++)
#if !defined(__STDC_VERSION__)
#define __STDC_VERSION__ 201112L
#endif

/** Properties ***************************************************************/
#ifdef __cplusplus
#ifndef restrict
#define restrict /*restrict*/
#endif
#endif

#if defined(i386) && !defined(__i386__)
#define __i386__ 1
#elif (defined(amd64) || defined(__amd64__)) && !defined(__x86_64__)
#define __x86_64__ 1
#endif

#if defined(__i386__)
#define __STDC_CONVENTION __cdecl
#define ASMDECL(ReturnType, Function) ReturnType __cdecl Function
#elif defined(__x86_64__)
#define __STDC_CONVENTION
#define ASMDECL(ReturnType, Function) ReturnType __cdecl Function
#elif defined(__aarch64__)
#define __STDC_CONVENTION
#define ASMDECL(ReturnType, Function) ReturnType Function
#endif

#if defined(__clang__)
    //  Clang 
    #define CRTEXPORT __declspec(dllexport)
    #define CRTIMPORT 
    #define CRTHIDE
    #define CRTEXTERN extern
#elif defined(_MSC_VER)
    //  Microsoft 
    #define CRTEXPORT __declspec(dllexport)
    #define CRTIMPORT __declspec(dllimport)
    #define CRTHIDE
    #define CRTEXTERN extern
#elif defined(__GNUC__)
    //  GCC
    #define CRTEXPORT __attribute__((visibility("default")))
    #define CRTIMPORT 
    #define CRTHIDE __attribute__((visibility("internal")))
    #define CRTEXTERN extern
#else
    //  do nothing and hope for the best?
    #define CRTEXPORT
    #define CRTIMPORT
    #define CRTHIDE
    #define CRTEXTERN extern
    #pragma warning Unknown dynamic link import/export semantics.
#endif

/**
 * @brief LibC implementation macro. We use PE dlls for Vali and that means
 * we make use of dllimport/dllexport notations. This is for some parts a pain
 * but in other scenarios this is nice. Switch between impl/use here.
 */
#ifdef __OSLIB_C_IMPLEMENTATION
#define __STDC_DECORATION CRTEXPORT
#else
#define __STDC_DECORATION CRTIMPORT
#endif //!__OSLIB_C_IMPLEMENTATION

#define CRTDECL(ReturnType, Function) __STDC_DECORATION ReturnType Function
#define CRTDECL_DATA(Type, Name)      __STDC_DECORATION Type Name
#if __STDC_VERSION__ >= 201112L || (defined(__cplusplus) && __cplusplus >= 201103L)
#define CRTDECL_NORETURN(Function)    __STDC_DECORATION _Noreturn void Function
#else
#define CRTDECL_NORETURN(Function)    __STDC_DECORATION void Function
#endif

#ifdef __STDC_LIB_EXT1__
#define CRTDECL_EX(ReturnType, Function) __STDC_DECORATION ReturnType Function;
#else
#define CRTDECL_EX(ReturnType, Function)
#endif //!__STDC_LIB_EXT1__

/**
 * @brief Module lifecycle actions dispatched to each PE/COFF module's
 * __CrtLibraryEntry (see library.c). A "module" here is the primary
 * executable or any loaded shared library, each statically linked against
 * its own copy of the CRT startup code (crtcoff.c) - the only way the CRT
 * can ask another module to run a step of its own lifecycle is by invoking
 * that module's single exported entry point with one of these codes.
 */

 // Module is being unloaded: run C++/C terminators, then release its TLS block.
#define DLL_ACTION_FINALIZE     0 // 0
// Module has been loaded: run thread-attach for the current thread, then
// C/C++ initializers. Assumes DLL_ACTION_TLSREGISTER already ran for every
// module in this process, i.e. the TLS module registry is already frozen.
#define DLL_ACTION_INITIALIZE   1 // 1
// A new thread is attaching: allocate/validate this module's TLS block for it.
#define DLL_ACTION_THREADATTACH 2 // 2
// A thread is detaching: run its thread-local destructors for this module.
#define DLL_ACTION_THREADDETACH 3 // 3
// Startup-only, first pass over every module before any is initialized:
// register this module's PE TLS template (address/size/alignment) with the
// shared module registry, without running any callbacks. This must happen,
// for every module, before __tls_prepare_modules() seals the registry and
// allocates the first thread's TLS blocks - which is why it is a distinct
// action from DLL_ACTION_INITIALIZE rather than folded into it.
#define DLL_ACTION_TLSREGISTER  4

#ifndef __CRT_INLINE
#define __CRT_INLINE __inline
#endif

#ifndef __EXTERN
#define __EXTERN extern
#endif

#ifndef _CODE_TAGS
#define _CODE_TAGS
#ifdef __cplusplus
#define _CODE_BEGIN extern "C" {
#define _CODE_END }
#else
#define _CODE_BEGIN
#define _CODE_END
#endif
#endif

/* Kernel/LibOS export definitions
 * Used by kernel to export functions for modules
 * (Should soon be removed tho), and used by LibOS
 * to export functions */
#ifdef MOLLENOS

/* API Interfaces */
#ifndef SERVICEAPI
#define SERVICEAPI static __inline
#define SERVICEABI __STDC_CONVENTION
#endif //!SERVICEAPI

/* Kernel Export for Modules */
#ifndef KERNELAPI
#define KERNELAPI __EXTERN
#define KERNELABI __STDC_CONVENTION
#endif //!KERNELAPI
#endif //MOLLENOS

#if (defined (__clang__))
#define PACKED_STRUCT(name, body) struct __attribute__((packed)) name body 
#define PACKED_TYPESTRUCT(name, body) typedef struct __attribute__((packed)) name body name##_t
#define PACKED_ATYPESTRUCT(opts, name, body) typedef opts struct __attribute__((packed)) name body name##_t
#elif (defined (__GNUC__))
#define PACKED_STRUCT(name, body) struct __attribute__((packed)) name body
#define PACKED_TYPESTRUCT(name, body) typedef struct __attribute__((packed)) name body name##_t
#define PACKED_ATYPESTRUCT(opts, name, body) typedef opts struct __attribute__((packed)) name body name##_t
#elif (defined (__arm__))
#define PACKED_STRUCT(name, body) __packed struct name body
#define PACKED_TYPESTRUCT(name, body) __packed typedef struct name body name##_t
#define PACKED_ATYPESTRUCT(opts, name, body) __packed typedef opts struct name body name##_t
#elif (defined (_MSC_VER))
#define PACKED_STRUCT(name, body) __pragma(pack(push, 1)) struct name body __pragma(pack(pop))
#define PACKED_TYPESTRUCT(name, body) __pragma(pack(push, 1)) typedef struct name body name##_t __pragma(pack(pop))
#define PACKED_ATYPESTRUCT(opts, name, body) __pragma(pack(push, 1)) typedef opts struct name body name##_t __pragma(pack(pop))
#else
#error Please define packed struct for the used compiler
#endif

#ifndef _In_
#define _In_
#define _In_Opt_
#endif

#ifndef _Out_
#define _Out_
#define _Out_Opt_
#endif

#ifndef _InOut_
#define _InOut_
#define _InOut_Opt_
#endif

// _M_IX86 is the Microsoft name for a 32-bit x86 target. Some imported code
// tests it instead of __i386__, so it is defined for i386 builds only. Defining
// it on amd64 or aarch64 makes such code believe it is built for 32-bit x86.
#if defined(__i386__) && !defined(_M_IX86)
#define _M_IX86 600
#endif

#ifndef _CRT_ALIGN
#if defined (__midl) || defined(__WIDL__)
#define _CRT_ALIGN(x)
#elif defined(_MSC_VER)
#define _CRT_ALIGN(x) __declspec(align(x))
#else
#define _CRT_ALIGN(x) __attribute__ ((aligned(x)))
#endif
#endif

#ifndef __CRTDECL
#define __CRTDECL __cdecl
#endif

#ifndef _CRT_UNUSED
#define _CRT_UNUSED(x) (void)x
#endif

/* Sometimes it's necessary to define __LITTLE_ENDIAN explicitly
 * but these catch some common cases. */
#if defined(i386) || defined(i486) || \
	defined(intel) || defined(x86) || defined(i86pc) || \
	defined(__alpha) || defined(__osf__) || defined(_X86_32)
#define __LITTLE_ENDIAN
#endif

#if defined(__i386__) || defined(i386) || defined(_X86_32)
#if !defined(_USE_32BIT_TIME_T) && !defined(_USE_64BIT_TIME_T)
#define _USE_32BIT_TIME_T
#endif
#else
#if defined(_USE_32BIT_TIME_T)
#error "Can't use 32 bit time structures in 64 bit mode"
#elif !defined(_USE_64BIT_TIME_T)
#define _USE_64BIT_TIME_T
#endif
#endif

#endif /* !__STDC_CRTDEF__ */
