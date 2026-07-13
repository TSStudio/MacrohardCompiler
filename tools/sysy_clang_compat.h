#pragma once

extern int getarray(int* array);
extern int getch(void);
extern int getfarray(float* array);
extern float getfloat(void);
extern int getint(void);
extern void putarray(int length, int* array);
extern void putch(int value);
extern void putf(const char* format, ...);
extern void putfarray(int length, float* array);
extern void putfloat(float value);
extern void putint(int value);
extern void _sysy_starttime(int line);
extern void _sysy_stoptime(int line);

#define starttime() _sysy_starttime(__LINE__)
#define stoptime() _sysy_stoptime(__LINE__)
