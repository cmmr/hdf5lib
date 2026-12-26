/* Opens files that were corrupted on purpose, to check that HDF5 reports an
   error for each instead of looping or recursing forever, or writing outside
   its buffers.  Every case starts as a valid file made in memory, then has a
   few bytes changed, so there are no fixtures to keep.  test-corrupt.r runs the
   cases in a child R process, under a time limit. */

#include <R.h>
#include <Rinternals.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <hdf5.h>
#include <hdf5lib.h>

/* HDF5's metadata checksum: not in the public headers, but in the library. */
uint32_t H5_checksum_metadata(const void *data, size_t len, uint32_t initval);

#define N_CASES 14
static const char *case_names[N_CASES] = {
  "global heap: free space object of size 0",
  "global heap: free space object smaller than its header",
  "global heap: object size that wraps around when padded",
  "global heap: object larger than its collection",
  "superblock: chunk B-tree rank of 0",
  "superblock extension: chunk B-tree rank of 0",
  "superblock extension: group B-tree rank of 0",
  "superblock extension: symbol table leaf rank of 0",
  "attribute: reference datatype too small for a reference",
  "contiguous storage: larger than any file",
  "chunked storage: a group's B-tree for an index",
  "virtual dataset: its own source",
  "virtual datasets: each the source of the other",
  "Blosc chunk: more Snappy data than fits in its block"
};

static void put_le(uint8_t *p, uint64_t value, int n) {
  for (int i = 0; i < n; i++) p[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_le(const uint8_t *p, int n) {
  uint64_t value = 0;
  for (int i = 0; i < n; i++) value |= (uint64_t)p[i] << (8 * i);
  return value;
}

/* The first occurrence of a byte pattern, or NULL */
static uint8_t *find_bytes(uint8_t *buf, size_t n, const void *pattern, size_t len) {
  for (size_t i = 0; i + len <= n; i++)
    if (memcmp(buf + i, pattern, len) == 0) return buf + i;
  return NULL;
}


/* --- A Valid File --- */
/* One dataset of variable-length strings, with an attribute of (null) object
   references, and one of integers in chunks, in a file whose chunk B-tree rank
   is 7 rather than the default 32, so that the file stores its B-tree ranks. */
static uint8_t *make_file(int superblock_ext, size_t *size) {

  const char *strings[3] = {"one", "two", "a longer third string"};
  hobj_ref_t  refs[3]    = {0, 0, 0};
  int         ints[3]    = {1, 2, 3};
  hsize_t     dim        = 3, chunk = 1;
  uint8_t    *image      = NULL;
  ssize_t     n          = -1;

  hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
  hid_t fcpl = H5Pcreate(H5P_FILE_CREATE);
  H5Pset_fapl_core(fapl, 65536, 0);
  H5Pset_libver_bounds(fapl, superblock_ext ? H5F_LIBVER_V18 : H5F_LIBVER_EARLIEST, H5F_LIBVER_LATEST);
  H5Pset_istore_k(fcpl, 7);

  hid_t fid   = H5Fcreate("corrupt_test.h5", H5F_ACC_TRUNC, fcpl, fapl);
  hid_t type  = H5Tcopy(H5T_C_S1);
  hid_t space = H5Screate_simple(1, &dim, NULL);
  H5Tset_size(type, H5T_VARIABLE);

  hid_t dset = H5Dcreate2(fid, "strings", type, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
  hid_t dcpl = H5Pcreate(H5P_DATASET_CREATE);
  H5Pset_chunk(dcpl, 1, &chunk);
  hid_t chunked = H5Dcreate2(fid, "chunked", H5T_NATIVE_INT, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
  hid_t attr = H5Acreate2(dset, "refs", H5T_STD_REF_OBJ, space, H5P_DEFAULT, H5P_DEFAULT);
  if (attr >= 0 && H5Awrite(attr, H5T_STD_REF_OBJ, refs) >= 0 &&
      H5Dwrite(dset, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, strings) >= 0 &&
      H5Dwrite(chunked, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, ints) >= 0 &&
      H5Fflush(fid, H5F_SCOPE_GLOBAL) >= 0)
    n = H5Fget_file_image(fid, NULL, 0);

  if (n > 0 && (image = (uint8_t *)malloc((size_t)n)) != NULL)
    n = H5Fget_file_image(fid, image, (size_t)n);

  H5Aclose(attr); H5Dclose(dset); H5Dclose(chunked); H5Pclose(dcpl); H5Sclose(space); H5Tclose(type); H5Fclose(fid);
  H5Pclose(fcpl); H5Pclose(fapl);

  *size = (n > 0) ? (size_t)n : 0;
  return image;
}


/* --- Its Corruption --- */

/* Header of the first global heap object with the given index.  A collection is
   a 16-byte header, then objects: index (2 bytes), reference count (2),
   reserved (4), size (8), and the data, padded to 8 bytes.  Object 0 is the
   free space, and its size counts its own header. */
static uint8_t *heap_object(uint8_t *image, size_t size, unsigned int idx) {
  uint8_t *heap = find_bytes(image, size, "GCOL\001", 5);
  if (heap == NULL) return NULL;
  uint64_t heap_size = get_le(heap + 8, 8);
  if (heap_size > (uint64_t)(size - (size_t)(heap - image))) return NULL;
  for (uint64_t at = 16; at + 16 <= heap_size; ) {
    uint64_t obj_size = get_le(heap + at + 8, 8);
    if (get_le(heap + at, 2) == idx) return heap + at;
    if (get_le(heap + at, 2) == 0) return NULL;
    at += 16 + (obj_size + 7) / 8 * 8;
  }
  return NULL;
}

static int corrupt_heap(uint8_t *image, size_t size, unsigned int idx, uint64_t obj_size) {
  uint8_t *obj = heap_object(image, size, idx);
  if (obj == NULL) return -1;
  put_le(obj + 8, obj_size, 8);
  return 0;
}

/* A version 1 superblock: the ranks are at bytes 16 (symbol table leaf), 18
   (group B-tree) and 24 (chunk B-tree). */
static int corrupt_superblock(uint8_t *image, size_t size) {
  if (size < 26 || image[8] != 1 || get_le(image + 24, 2) != 7) return -1;
  put_le(image + 24, 0, 2);
  return 0;
}

/* Later superblocks keep the ranks (chunk B-tree, group B-tree, leaf) in a
   message of the superblock extension's object header, which has a checksum. */
static int corrupt_superblock_ext(uint8_t *image, size_t size, int which) {

  static const uint8_t ranks[7] = {0, 7, 0, 16, 0, 4, 0};
  if (size < 28 || image[8] < 2) return -1;
  uint64_t addr = get_le(image + 20, 8);
  if (addr > size - 32) return -1;

  uint8_t *ohdr = image + addr;
  if (memcmp(ohdr, "OHDR\002", 5) != 0) return -1;
  int     flags  = ohdr[5];
  int     nbytes = 1 << (flags & 3);
  size_t  prefix = 6 + ((flags & 0x20) ? 16 : 0) + ((flags & 0x10) ? 4 : 0);
  size_t  len    = prefix + (size_t)nbytes + (size_t)get_le(ohdr + prefix, nbytes);
  if (len + 4 > size - addr) return -1;

  uint8_t *msg = find_bytes(ohdr, len, ranks, sizeof(ranks));
  if (msg == NULL) return -1;
  put_le(msg + 1 + 2 * which, 0, 2);
  put_le(ohdr + len, H5_checksum_metadata(ohdr, len, 0), 4);
  return 0;
}

/* An object reference's datatype: version 1, class 7, no flags, then its size.
   The object header holding it is of the first version, without a checksum. */
static int corrupt_attribute(uint8_t *image, size_t size) {
  static const uint8_t datatype[8] = {0x17, 0, 0, 0, 8, 0, 0, 0};
  uint8_t *p = find_bytes(image, size, datatype, sizeof(datatype));
  if (p == NULL) return -1;
  put_le(p + 4, 1, 4);
  return 0;
}

/* The dataset's layout: version 3 or 4, class 1 (contiguous), then the storage's
   address and size: 3 strings, at 16 bytes each. */
static int corrupt_storage(uint8_t *image, size_t size) {
  for (size_t i = 0; i + 18 <= size; i++) {
    uint8_t *p = image + i;
    if ((p[0] == 3 || p[0] == 4) && p[1] == 1 && get_le(p + 10, 8) == 48) {
      put_le(p + 10, UINT64_C(1) << 63, 8);
      return 0;
    }
  }
  return -1;
}

/* The chunked dataset's layout: version 3, class 2 (chunked), one dimension more
   than the dataset has, then the address of its B-tree.  Point it at the root
   group's, which comes first in the file. */
static int corrupt_chunk_index(uint8_t *image, size_t size) {
  uint8_t *root = find_bytes(image, size, "TREE\000", 5);
  if (root == NULL) return -1;
  for (size_t i = 0; i + 11 <= size; i++) {
    uint8_t *p = image + i;
    uint64_t addr = get_le(p + 3, 8);
    if (p[0] == 3 && p[1] == 2 && p[2] == 2 && addr < size - 5 && memcmp(image + addr, "TREE\001", 5) == 0) {
      put_le(p + 3, (uint64_t)(root - image), 8);
      return 0;
    }
  }
  return -1;
}

static int corrupt_file(uint8_t *image, size_t size, int which) {
  switch (which) {
    case 0:  return corrupt_heap(image, size, 0, 0);
    case 1:  return corrupt_heap(image, size, 0, 8);
    case 2:  return corrupt_heap(image, size, 1, UINT64_C(0xFFFFFFFFFFFFFFF9));
    case 3:  return corrupt_heap(image, size, 1, 1 << 20);
    case 4:  return corrupt_superblock(image, size);
    case 8:  return corrupt_attribute(image, size);
    case 9:  return corrupt_storage(image, size);
    case 10: return corrupt_chunk_index(image, size);
    default: return corrupt_superblock_ext(image, size, which - 5);
  }
}


/* --- Its Use --- */
/* Read the strings and references, add a dataset with several chunks and a group
   with several members, and read the integers.  Then delete the strings, whether
   or not the rest went well.  Returns 0 if all of it works, or -1. */
static int use_file(uint8_t *image, size_t size) {

  int     result    = -1;
  char   *strs[3]   = {NULL, NULL, NULL};
  int     values[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  hsize_t dim = 8, chunk = 1;
  char    name[16];
  hobj_ref_t refs[3];

  hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
  H5Pset_fapl_core(fapl, 65536, 0);
  H5Pset_file_image(fapl, image, size);
  H5Pset_libver_bounds(fapl, H5F_LIBVER_EARLIEST, H5F_LIBVER_LATEST);
  hid_t fid = H5Fopen("corrupt_test.h5", H5F_ACC_RDWR, fapl);
  H5Pclose(fapl);
  if (fid < 0) return -1;

  hid_t type   = H5Tcopy(H5T_C_S1);
  hid_t space  = H5Screate_simple(1, &dim, NULL);
  hid_t dcpl   = H5Pcreate(H5P_DATASET_CREATE);
  hid_t dset   = -1, chunks = -1, group = -1, attr = -1, chunked = -1;
  H5Tset_size(type, H5T_VARIABLE);
  H5Pset_chunk(dcpl, 1, &chunk);

  if ((dset = H5Dopen2(fid, "strings", H5P_DEFAULT)) < 0) goto done;
  if (H5Dread(dset, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, strs) < 0) goto done;
  if (strs[2] == NULL || strcmp(strs[2], "a longer third string") != 0) goto done;

  if ((attr = H5Aopen(dset, "refs", H5P_DEFAULT)) < 0) goto done;
  if (H5Aread(attr, H5T_STD_REF_OBJ, refs) < 0) goto done;

  chunks = H5Dcreate2(fid, "chunks", H5T_NATIVE_INT, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);
  if (chunks < 0) goto done;
  if (H5Dwrite(chunks, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0) goto done;

  if ((group = H5Gcreate2(fid, "group", H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT)) < 0) goto done;
  for (int i = 0; i < 20; i++) {
    snprintf(name, sizeof(name), "link%d", i);
    if (H5Lcreate_soft("/strings", group, name, H5P_DEFAULT, H5P_DEFAULT) < 0) goto done;
  }
  if ((chunked = H5Dopen2(fid, "chunked", H5P_DEFAULT)) < 0) goto done;
  if (H5Dread(chunked, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0) goto done;
  if (values[0] != 1 || values[2] != 3) goto done;

  if (H5Fflush(fid, H5F_SCOPE_GLOBAL) < 0) goto done;
  result = 0;

done:
  for (int i = 0; i < 3; i++) if (strs[i] != NULL) H5free_memory(strs[i]);
  if (group  >= 0) H5Gclose(group);
  if (chunks >= 0) H5Dclose(chunks);
  if (attr   >= 0) H5Aclose(attr);
  if (chunked >= 0) H5Dclose(chunked);
  if (dset   >= 0) H5Dclose(dset);
  H5Pclose(dcpl); H5Sclose(space); H5Tclose(type);
  if (H5Ldelete(fid, "strings", H5P_DEFAULT) < 0) result = -1;
  if (H5Fclose(fid) < 0) result = -1;
  return result;
}


/* --- Virtual Datasets in a Circle --- */
/* These need no corruption: "one" takes its values from `source`, and "two"
   from "one".  Returns 0 if reading and writing "one" and "two" all fail. */
static int use_circle(const char *source) {

  int     values[4] = {0, 0, 0, 0}, result = -1;
  hsize_t dim       = 4;
  hid_t   fapl      = H5Pcreate(H5P_FILE_ACCESS);
  hid_t   space     = H5Screate_simple(1, &dim, NULL);
  hid_t   dcpl1     = H5Pcreate(H5P_DATASET_CREATE);
  hid_t   dcpl2     = H5Pcreate(H5P_DATASET_CREATE);

  H5Pset_fapl_core(fapl, 65536, 0);
  hid_t fid = H5Fcreate("circle_test.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
  H5Pset_virtual(dcpl1, space, ".", source, space);
  H5Pset_virtual(dcpl2, space, ".", "one",  space);
  hid_t one = H5Dcreate2(fid, "one", H5T_NATIVE_INT, space, H5P_DEFAULT, dcpl1, H5P_DEFAULT);
  hid_t two = H5Dcreate2(fid, "two", H5T_NATIVE_INT, space, H5P_DEFAULT, dcpl2, H5P_DEFAULT);

  if (one >= 0 && two >= 0 &&
      H5Dread(one,  H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0 &&
      H5Dread(two,  H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0 &&
      H5Dwrite(one, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0 &&
      H5Dwrite(two, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, values) < 0)
    result = 0;

  if (one >= 0) H5Dclose(one);
  if (two >= 0) H5Dclose(two);
  H5Pclose(dcpl1); H5Pclose(dcpl2); H5Sclose(space); H5Pclose(fapl);
  if (H5Fclose(fid) < 0) result = -1;
  return result;
}


/* --- A Blosc Chunk --- */
/* A chunk of 4096 bytes, compressed as one Snappy block, whose Snappy data
   expands to 1 MB.  Returns 0 if reading it fails. */
#define SNAPPY_COPIES 16384
static int use_snappy(void) {

  unsigned int cd[7]  = {0, 0, 0, 0, 5, 0, 3};   /* level 5, no shuffle, Snappy */
  hsize_t      dim    = 4096, offset = 0;
  size_t       csize  = 16 + 4 + 4 + 5 + 3 * SNAPPY_COPIES;
  uint8_t     *chunk  = (uint8_t *)calloc(csize, 1), *data = (uint8_t *)malloc(4096);
  int          result = -1;

  /* Blosc's header: versions, flags (not split, Snappy), type size, then the
     sizes of the data, of a block, and of the chunk; then the only block's
     place in the chunk, and its size */
  uint8_t *p = chunk;
  p[0] = 2; p[1] = 1; p[2] = 0x50; p[3] = 1;
  put_le(p + 4, 4096, 4); put_le(p + 8, 4096, 4); put_le(p + 12, csize, 4);
  put_le(p + 16, 20, 4);  put_le(p + 20, csize - 24, 4);
  /* Snappy's: the expanded size, a literal byte, and copies of 64 bytes */
  p += 24;
  put_le(p, 0x408081, 3); p += 3;                /* 1 + 64 * SNAPPY_COPIES */
  *p++ = 0; *p++ = 'a';
  for (int i = 0; i < SNAPPY_COPIES; i++) { *p++ = 63 << 2 | 2; *p++ = 1; *p++ = 0; }

  hdf5lib_register_all_filters();
  hid_t fapl  = H5Pcreate(H5P_FILE_ACCESS);
  hid_t space = H5Screate_simple(1, &dim, NULL);
  hid_t dcpl  = H5Pcreate(H5P_DATASET_CREATE);
  H5Pset_fapl_core(fapl, 65536, 0);
  H5Pset_chunk(dcpl, 1, &dim);
  H5Pset_filter(dcpl, 32001, H5Z_FLAG_MANDATORY, 7, cd);
  hid_t fid  = H5Fcreate("snappy_test.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
  hid_t dset = H5Dcreate2(fid, "snappy", H5T_NATIVE_UINT8, space, H5P_DEFAULT, dcpl, H5P_DEFAULT);

  if (dset >= 0 && H5Dwrite_chunk(dset, H5P_DEFAULT, 0, &offset, csize, chunk) >= 0 &&
      H5Dread(dset, H5T_NATIVE_UINT8, H5S_ALL, H5S_ALL, H5P_DEFAULT, data) < 0)
    result = 0;

  H5Dclose(dset); H5Pclose(dcpl); H5Sclose(space); H5Pclose(fapl);
  if (H5Fclose(fid) < 0) result = -1;
  free(chunk); free(data);
  return result;
}


/* Run one case: its name if HDF5 reported an error, or an R error if not */
SEXP C_corrupt_test(SEXP sexp_case) {

  int      which  = Rf_asInteger(sexp_case);
  size_t   size   = 0;
  int      valid, corrupted, refused;

  if (which < 0 || which >= N_CASES) return R_NilValue;
  H5Eset_auto2(H5E_DEFAULT, NULL, NULL);

  if (which >= 11) {
    if ((which == 13 ? use_snappy() : use_circle(which == 11 ? "one" : "two")) < 0)
      Rf_error("%s: HDF5 reported no error", case_names[which]);
    return Rf_mkString(case_names[which]);
  }

  uint8_t *image = make_file(which >= 5 && which <= 7, &size);
  if (image == NULL) Rf_error("Could not make a file to corrupt");

  valid     = use_file(image, size) == 0;
  corrupted = corrupt_file(image, size, which) == 0;
  refused   = corrupted && use_file(image, size) < 0;
  free(image);

  if (!valid)     Rf_error("%s: the file did not work before it was corrupted", case_names[which]);
  if (!corrupted) Rf_error("%s: could not find the bytes to corrupt", case_names[which]);
  if (!refused)   Rf_error("%s: HDF5 reported no error", case_names[which]);

  return Rf_mkString(case_names[which]);
}
