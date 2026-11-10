#ifndef LIBC_CTYPE_H
#define LIBC_CTYPE_H

#define toupper(c) \
    (((unsigned char)(c) >= (unsigned char)'a' && \
      (unsigned char)(c) <= (unsigned char)'z') \
         ? (int)((unsigned char)(c) - (unsigned char)'a' + (unsigned char)'A') \
         : (int)(unsigned char)(c))

#endif
