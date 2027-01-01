#ifndef KH_GAME_FOLDER_H
#define KH_GAME_FOLDER_H
#include <stdio.h>
#include <sys/stat.h>
int kh_folder_scan(void);
int kh_folder_choose(void);
void kh_folder_default(void);
int kh_folder_count(void);
const char *kh_folder_file(int i);
int kh_folder_is_virtual(const char *p);
FILE *kh_game_fopen(const char *p,const char *mode);
int kh_game_stat(const char *p,struct stat *st);
#ifndef KH_GAME_FOLDER_IMPL
#define fopen(p,m) kh_game_fopen((p),(m))
#define stat(p,s) kh_game_stat((p),(s))
#endif
#endif
