/* The little JSON that ota_stage.c and ota_receive.c read: a cursor in a text that need not end with a zero. */
#ifndef BSP_OTA_JSON_H
#define BSP_OTA_JSON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct text { const char *start, *at, *end; };

static inline char peek(struct text *t)
{
  while (t->at < t->end && strchr(" \t\r\n", *t->at) && *t->at)
    t->at++;
  return t->at < t->end ? *t->at : 0;
}

static inline bool take(struct text *t, char c)
{
  if (peek(t) != c)
    return false;
  t->at++;
  return true;
}

/* Copies a string without its quotes. Escapes other than \" \\ \/ are refused: no name or path has them. */
static inline bool take_string(struct text *t, char *out, size_t size)
{
  if (!take(t, '"'))
    return false;
  for (size_t used = 0; t->at < t->end; )
    {
      char c = *t->at++;
      if (c == '"')
        {
          out[used] = 0;
          return true;
        }

      if (c == '\\')
        {
          if (t->at == t->end || !strchr("\"\\/", *t->at) || !*t->at)
            return false;
          c = *t->at++;
        }

      if ((unsigned char)c < 0x20 || used + 1 >= size)
        return false;
      out[used++] = c;
    }

  return false;
}

static inline bool take_number(struct text *t, uint32_t *out)
{
  uint64_t value = 0;
  const char *first = (peek(t), t->at);
  while (t->at < t->end && *t->at >= '0' && *t->at <= '9' && value <= UINT32_MAX)
    value = value * 10 + (uint64_t)(*t->at++ - '0');
  if (t->at == first || value > UINT32_MAX || (t->at < t->end && strchr(".eE", *t->at) && *t->at))
    return false;
  *out = (uint32_t)value;
  return true;
}

static inline bool skip_value(struct text *t, int depth)
{
  char c = peek(t);
  if (c == '"')
    {
      for (t->at++; t->at < t->end; t->at++)
        if (*t->at == '\\')
          t->at++;
        else if (*t->at == '"')
          return t->at++, true;
      return false;
    }

  if (c == '{' || c == '[')
    {
      char close = c == '{' ? '}' : ']';
      t->at++;
      if (depth > 8)
        return false;
      if (take(t, close))
        return true;
      do
        {
          if (c == '{' && (peek(t) != '"' || !skip_value(t, depth + 1) || !take(t, ':')))
            return false;
          if (!skip_value(t, depth + 1))
            return false;
        }
      while (take(t, ','));
      return take(t, close);
    }

  const char *first = t->at;
  while (t->at < t->end && *t->at && !strchr(" \t\r\n,]}", *t->at))
    t->at++;
  return t->at > first;
}

#endif
