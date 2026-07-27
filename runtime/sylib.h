#pragma once

#ifdef __cplusplus
extern "C" {
#endif

int getint(void);
int getch(void);
float getfloat(void);
int getarray(int array[]);
int getfarray(float array[]);

void putint(int value);
void putch(int value);
void putfloat(float value);
void putarray(int count, const int array[]);
void putfarray(int count, const float array[]);
void putf(const char* format, ...);

void _sysy_starttime(int line);
void _sysy_stoptime(int line);

#ifdef __cplusplus
}
#endif
