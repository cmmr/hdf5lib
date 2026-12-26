#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include <R_ext/Error.h>
#include <stdlib.h>
#include <hdf5.h>
#include <blosc.h>
#include <blosc2.h>
#include <blosc2/codecs-registry.h>
#include "hdf5lib.h"

/* --- Declare HDF5 Filters --- */
extern const H5Z_class2_t blosc_class;
extern const H5Z_class2_t blosc2_class;
extern const H5Z_class2_t bshuf_class;
extern const H5Z_class2_t bzip2_class;
extern const H5Z_class2_t lz4_class;
extern const H5Z_class2_t lzf_class;
extern const H5Z_class2_t snappy_class;
extern const H5Z_class2_t zfp_class;
extern const H5Z_class2_t zstd_class;

extern const H5Z_class2_t bitgroom_shim_class;
extern const H5Z_class2_t granularbr_shim_class;
extern const H5Z_class2_t bitround_shim_class;

/* --- Declare C-Blosc2 Globals & Codecs --- */
extern blosc2_codec ndlz_codec;
extern blosc2_codec zfp_prec_codec;
extern blosc2_codec zfp_acc_codec;
extern blosc2_codec zfp_rate_codec;

/* --- Internal Blosc2 Registration (Bypasses User ID Boundary) --- */
extern int register_codec_private(blosc2_codec *codec);

/* --- Blosc2 Plugin's Cached Contexts (see blosc2_plugin.c) --- */
extern void blosc2_plugin_free_contexts(void);


/* --- Windows Process Exit --- */

/* A Windows process exits by killing every thread but the one exiting, and
   only then running each DLL's atexit handlers -- HDF5's among them, as
   hdf5lib is linked into the consumer's DLL.  By the time HDF5 shuts down
   there, the Blosc worker threads are gone, and freeing their pools would wait
   on them forever (winpthreads' pthread_cond_destroy() waits for the workers a
   broadcast woke; c-blosc's pool waits at a barrier for its workers); nor can
   a new thread start.  ntdll's RtlDllShutdownInProgress() tells this stage
   apart.  It is looked up at registration, so consumers link nothing new. */
#ifdef _WIN32
typedef BOOLEAN (WINAPI *dll_shutdown_fn)(void);
static dll_shutdown_fn dll_shutdown_in_progress = NULL;
#endif

int hdf5lib_blosc_threads_gone(void) {
#ifdef _WIN32
  return dll_shutdown_in_progress != NULL && dll_shutdown_in_progress();
#else
  return 0;
#endif
}


/* --- Blosc Thread Count --- */

/* c-blosc1 cannot run more threads than this. */
#define HDF5LIB_BLOSC_MAX_THREADS 256

/* 0 means "not set": fall back to BLOSC_NTHREADS, then to one thread.  HDF5
   serialises every filter call, so plain reads and writes are enough here as
   long as the setter is not called while another thread is doing I/O. */
static int blosc_nthreads_setting = 0;

int hdf5lib_set_blosc_nthreads(int nthreads) {
  int previous = blosc_nthreads_setting;
  if (nthreads < 0) nthreads = 0;
  if (nthreads > HDF5LIB_BLOSC_MAX_THREADS) nthreads = HDF5LIB_BLOSC_MAX_THREADS;
  blosc_nthreads_setting = nthreads;
  return previous;
}

int hdf5lib_get_blosc_nthreads(void) {
  /* HDF5 may still write chunks while a Windows process exits, but only on
     the one thread left. */
  if (hdf5lib_blosc_threads_gone()) return 1;

  /* c-blosc lets BLOSC_NTHREADS override the thread count its callers ask for,
     so honour it the same way rather than have it win in some code paths only. */
  const char *env = getenv("BLOSC_NTHREADS");
  if (env != NULL) {
    char *end;
    long n = strtol(env, &end, 10);
    if (end != env && n > 0)
      return (n > HDF5LIB_BLOSC_MAX_THREADS) ? HDF5LIB_BLOSC_MAX_THREADS : (int)n;
  }
  return (blosc_nthreads_setting > 0) ? blosc_nthreads_setting : 1;
}

/* --- Registration Macros --- */
#define REG_BLOSC2_CODEC(codec_ptr, name_str) do { \
    if (register_codec_private(codec_ptr) < 0) { \
        Rf_warning("[HDF5LIB ERROR]: Failed to register Blosc2 codec: %s", name_str); \
        err = -1; \
    } \
} while(0)

#define REG_HDF5_FILTER(filter_ptr, name_str) do { \
    if (H5Zregister(filter_ptr) < 0) { \
        Rf_warning("[HDF5LIB ERROR]: Failed to register HDF5 filter: %s", name_str); \
        err = -1; \
    } \
} while(0)

/* The read-only quantizer shims, and whether each is registered.  A shim can
   only read, and HDF5 consults registered filters before it searches
   HDF5_PLUGIN_PATH, so registering one over a real plugin (which can also
   write) would block writing that format.  Each is therefore registered only
   where no filter has its ID already -- H5Zfilter_avail() loads the plugin if
   one is installed -- and teardown unregisters only the shims registered. */
static const H5Z_class2_t *const quantizer_shims[] = {
  &bitgroom_shim_class, &granularbr_shim_class, &bitround_shim_class };
#define N_SHIMS (sizeof(quantizer_shims) / sizeof(quantizer_shims[0]))
static int shim_registered[N_SHIMS] = {0};

/* HDF5 runs this as it shuts down, at H5close() or at exit.  Both Blosc plugins
   keep worker threads between chunks: c-blosc in its global pool, the Blosc2
   plugin in its cached contexts, and c-blosc2 in pools it holds on to once no
   context uses them.  Join them here, so that a process does not end with them
   still running (valgrind reports their thread-local storage as "possibly
   lost").  These calls are safe in a forked child, which has none.  A Windows
   process that is exiting has no threads left to join, and returns their memory
   to the system itself. */
static void release_blosc_threads(void *ctx) {
  (void)ctx;
  if (hdf5lib_blosc_threads_gone()) return;
  blosc2_plugin_free_contexts();
  blosc2_free_resources();
  blosc_free_resources();
}


/* --- Registration Function --- */
herr_t hdf5lib_register_all_filters(void) {
    herr_t err = 0;

#ifdef _WIN32
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != NULL)
        dll_shutdown_in_progress = (dll_shutdown_fn)(void (*)(void))
            GetProcAddress(ntdll, "RtlDllShutdownInProgress");
#endif

    /* Initialize Blosc engines globally */
    blosc_init();
    blosc2_init();

    if (H5atclose(release_blosc_threads, NULL) < 0) {
        Rf_warning("[HDF5LIB ERROR]: Failed to register the Blosc thread cleanup");
        err = -1;
    }

    /* Use the standard API for modern codecs (IDs >= 32) and verify success */
    REG_BLOSC2_CODEC(&ndlz_codec, "ndlz");
    REG_BLOSC2_CODEC(&zfp_prec_codec, "zfp_prec");
    REG_BLOSC2_CODEC(&zfp_acc_codec, "zfp_acc");
    REG_BLOSC2_CODEC(&zfp_rate_codec, "zfp_rate");

    /* Register the standalone HDF5 plugins and verify success */
    REG_HDF5_FILTER(&blosc_class, "blosc");
    REG_HDF5_FILTER(&blosc2_class, "blosc2");
    REG_HDF5_FILTER(&bshuf_class, "bshuf");
    REG_HDF5_FILTER(&bzip2_class, "bzip2");
    REG_HDF5_FILTER(&lz4_class, "lz4");
    REG_HDF5_FILTER(&lzf_class, "lzf");
    REG_HDF5_FILTER(&snappy_class, "snappy");
    REG_HDF5_FILTER(&zfp_class, "zfp");
    REG_HDF5_FILTER(&zstd_class, "zstd");

    for (size_t i = 0; i < N_SHIMS; i++) {
        if (shim_registered[i] || H5Zfilter_avail(quantizer_shims[i]->id) > 0) continue;
        if (H5Zregister(quantizer_shims[i]) < 0) {
            Rf_warning("[HDF5LIB ERROR]: Failed to register HDF5 filter: %s", quantizer_shims[i]->name);
            err = -1;
        } else {
            shim_registered[i] = 1;
        }
    }

    return err;
}


/* --- Cleanup Function --- */
herr_t hdf5lib_destroy_all_filters(void) {

  /* Unregister standalone HDF5 plugins to prevent dangling pointers 
     if the R package's shared object is dynamically unloaded. */
  H5Zunregister(blosc_class.id);
  H5Zunregister(blosc2_class.id);
  H5Zunregister(bshuf_class.id);
  H5Zunregister(bzip2_class.id);
  H5Zunregister(lz4_class.id);
  H5Zunregister(lzf_class.id);
  H5Zunregister(snappy_class.id);
  H5Zunregister(zfp_class.id);
  H5Zunregister(zstd_class.id);

  for (size_t i = 0; i < N_SHIMS; i++) {
    if (shim_registered[i]) H5Zunregister(quantizer_shims[i]->id);
    shim_registered[i] = 0;
  }

  /* Safely tear down the Blosc thread pools and TLS memory.  The Blosc2 plugin's
     cached contexts hold worker threads of their own, so release them first.
     Skip it all in a Windows process that is exiting (see above), should a
     consumer call this from its own atexit handler or a static destructor. */
  if (!hdf5lib_blosc_threads_gone()) {
    blosc2_plugin_free_contexts();
    blosc_destroy();
    blosc2_destroy();
  }

  return 0;
}
