#ifndef MACROHARD_FINALS_VECTOR_COMPAT_H
#define MACROHARD_FINALS_VECTOR_COMPAT_H

typedef int int4 __attribute__((vector_size(16)));
typedef float float4 __attribute__((vector_size(16)));

int getint(void);
int getch(void);
int getarray(int values[]);
float getfloat(void);
int getfarray(float values[]);
void putint(int value);
void putch(int value);
void putarray(int count, int values[]);
void putfloat(float value);
void putfarray(int count, float values[]);

#endif
