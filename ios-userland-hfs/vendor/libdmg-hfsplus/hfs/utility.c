#include <stdlib.h>
#include <stdio.h>
#include <hfs/hfsplus.h>

void hfs_panic(const char* hfs_panicString) {
  fprintf(stderr, "%s\n", hfs_panicString);
  exit(1);
}

void printUnicode(HFSUniStr255* str) {
  int i;
  
  for(i = 0; i < str->length; i++) {
    printf("%c", (char)(str->unicode[i] & 0xff));
  }
}

char* unicodeToAscii(HFSUniStr255* str) {
  char *result = malloc((size_t)str->length * 4 + 1), *p = result;
  ASSERT(result != NULL, "Unicode filename allocation");
  for (unsigned i = 0; i < str->length; ++i) {
    uint32_t c = str->unicode[i];
    if (c == '/') c = ':'; /* HFS POSIX name translation */
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 1 >= str->length || str->unicode[i+1] < 0xdc00 || str->unicode[i+1] > 0xdfff)
        hfs_panic("invalid UTF-16 filename");
      c = 0x10000 + ((c - 0xd800) << 10) + (str->unicode[++i] - 0xdc00);
    } else if (c >= 0xdc00 && c <= 0xdfff) hfs_panic("invalid UTF-16 filename");
    if (c < 0x80) *p++ = c;
    else if (c < 0x800) { *p++ = 0xc0 | (c >> 6); *p++ = 0x80 | (c & 63); }
    else if (c < 0x10000) {
      *p++ = 0xe0 | (c >> 12); *p++ = 0x80 | ((c >> 6) & 63); *p++ = 0x80 | (c & 63);
    } else {
      *p++ = 0xf0 | (c >> 18); *p++ = 0x80 | ((c >> 12) & 63);
      *p++ = 0x80 | ((c >> 6) & 63); *p++ = 0x80 | (c & 63);
    }
  }
  *p = 0;
  return result;
}
