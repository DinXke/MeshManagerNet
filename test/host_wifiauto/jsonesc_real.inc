static void jsonEsc(char *dest, size_t max, const char *src) {
  if (max == 0) return;
  size_t o = 0;

  for (const unsigned char *p = (const unsigned char *)src; *p; ) {
    unsigned char c = *p;

    if (c == '"' || c == '\\') {
      if (o + 2 >= max) break;
      dest[o++] = '\\';
      dest[o++] = (char)c;
      p++;
    } else if (c == '\n' || c == '\r' || c == '\t') {
      /* Written out rather than dropped, since 1.11.0. One value in the sweep
       * is a tree whose line breaks and indentation ARE the value -- see
       * cmd:region -- and dropping them turned fourteen lines into one
       * unreadable run of region names. The two-character form keeps the
       * "twice the source is always enough" sizing every caller here relies on,
       * which is exactly why the other control characters are still dropped
       * instead of written as \u00XX: six bytes per character would break it. */
      if (o + 2 >= max) break;
      dest[o++] = '\\';
      dest[o++] = (c == '\n') ? 'n' : (c == '\r') ? 'r' : 't';
      p++;
    } else if (c < 0x20) {
      p++;                                   // dropped; see above
    } else if (c < 0x80) {
      if (o + 1 >= max) break;
      dest[o++] = (char)c;
      p++;
    } else {
      /* The lead byte says how many bytes belong to this character. The gaps in
       * the ranges are not tidiness: 0xC0/0xC1 and 0xF5..0xFF cannot start a
       * legal sequence at all, and a byte in 0x80..0xBF is a continuation that
       * arrived without its lead. All three mean the text is already damaged,
       * and there is nothing to repair it with -- so we stop here and publish
       * the part that is still a valid string. */
      size_t len = 0;
      if (c >= 0xC2 && c <= 0xDF)      len = 2;
      else if (c >= 0xE0 && c <= 0xEF) len = 3;
      else if (c >= 0xF0 && c <= 0xF4) len = 4;
      if (len == 0) break;

      size_t i = 1;
      while (i < len && (p[i] & 0xC0) == 0x80) i++;
      if (i < len) break;                    // cut short: stop on the boundary
      if (o + len >= max) break;
      for (i = 0; i < len; i++) dest[o++] = (char)p[i];
      p += len;
    }
  }
  dest[o] = 0;
}
