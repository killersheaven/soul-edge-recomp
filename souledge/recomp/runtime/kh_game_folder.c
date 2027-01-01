#define KH_GAME_FOLDER_IMPL
#include "kh_game_folder.h"
#include <SDL.h>
#include <jni.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
static char *files[4096];
static int nfiles;
static const char prefix[]="kh-saf:/";
int kh_folder_is_virtual(const char *p){return p && !strncmp(p,prefix,sizeof(prefix)-1);}
int kh_folder_count(void){return nfiles;}
const char *kh_folder_file(int i){return i>=0&&i<nfiles?files[i]:NULL;}
static void clear_files(void){for(int i=0;i<nfiles;i++)free(files[i]);nfiles=0;}
static int exc(JNIEnv *e){if((*e)->ExceptionCheck(e)){(*e)->ExceptionClear(e);return 1;}return 0;}
static jobject act(JNIEnv **out,jclass *cls){
    JNIEnv *e=(JNIEnv *)SDL_AndroidGetJNIEnv();
    if(!e)return NULL;
    jobject a=(jobject)SDL_AndroidGetActivity();
    if(!a)return NULL;
    *cls=(*e)->GetObjectClass(e,a);
    *out=e;
    if(!*cls){(*e)->DeleteLocalRef(e,a);return NULL;}
    return a;
}
static void release(JNIEnv *e,jobject a,jclass cls){
    (*e)->DeleteLocalRef(e,cls);(*e)->DeleteLocalRef(e,a);
}
static int invoke_int(const char *method,int fallback){
    JNIEnv *e=NULL;jclass cls=NULL;jobject a=act(&e,&cls);if(!a)return fallback;
    jmethodID m=(*e)->GetMethodID(e,cls,method,"()I");
    int result=fallback;if(m)result=(*e)->CallIntMethod(e,a,m);
    if(exc(e))result=fallback;release(e,a,cls);return result;
}
static int invoke_void(const char *method){
    JNIEnv *e=NULL;jclass cls=NULL;jobject a=act(&e,&cls);if(!a)return 0;
    jmethodID m=(*e)->GetMethodID(e,cls,method,"()V");
    if(m)(*e)->CallVoidMethod(e,a,m);
    int ok=m&&!exc(e);if(!m)exc(e);release(e,a,cls);return ok;
}
int kh_folder_choose(void){
    if(!invoke_void("chooseGameFolder"))return -2;
    // Native launcher is on the SDL thread; Android UI thread receives result.
    for(;;){int result=invoke_int("getFolderResult",-2);if(result)return result;
        SDL_PumpEvents();SDL_Delay(100);}
}
void kh_folder_default(void){invoke_void("useDefaultFolder");}
int kh_folder_scan(void){
    clear_files();
    JNIEnv *e=NULL;jclass cls=NULL;jobject a=act(&e,&cls);if(!a)return 0;
    jmethodID m=(*e)->GetMethodID(e,cls,"scanGameFolder","()[Ljava/lang/String;");
    jobjectArray array=m?(jobjectArray)(*e)->CallObjectMethod(e,a,m):NULL;
    int failed=exc(e);if(failed||!m){release(e,a,cls);return 1;}
    if(!array){release(e,a,cls);return 0;}
    jsize count=(*e)->GetArrayLength(e,array);
    for(jsize i=0;i<count&&nfiles<4096;i++){
        jstring str=(jstring)(*e)->GetObjectArrayElement(e,array,i);
        if(!str)continue;
        const char *s=(*e)->GetStringUTFChars(e,str,NULL);
        if(s){if(kh_folder_is_virtual(s)&&strlen(s)<1000){char *copy=strdup(s);if(copy)files[nfiles++]=copy;}
             (*e)->ReleaseStringUTFChars(e,str,s);}
        (*e)->DeleteLocalRef(e,str);
    }
    (*e)->DeleteLocalRef(e,array);release(e,a,cls);return 1;
}
static int open_virtual(const char *path){
    JNIEnv *e=NULL;jclass cls=NULL;jobject a=act(&e,&cls);if(!a)return -1;
    jmethodID m=(*e)->GetMethodID(e,cls,"openGameFile","(Ljava/lang/String;)I");
    int fd=-1;jstring s=m?(*e)->NewStringUTF(e,path):NULL;
    if(s){fd=(*e)->CallIntMethod(e,a,m,s);(*e)->DeleteLocalRef(e,s);}
    if(exc(e)){if(fd>=0)close(fd);fd=-1;}
    release(e,a,cls);return fd;
}
FILE *kh_game_fopen(const char *p,const char *mode){
    if(!kh_folder_is_virtual(p))return fopen(p,mode);
    if(strcmp(mode,"r")&&strcmp(mode,"rb")){errno=EACCES;return NULL;}
    int fd=open_virtual(p);if(fd<0){errno=ENOENT;return NULL;}
    if(lseek(fd,0,SEEK_SET)<0){close(fd);return NULL;}
    FILE *f=fdopen(fd,mode);if(!f)close(fd);return f;
}
int kh_game_stat(const char *p,struct stat *st){
    if(!kh_folder_is_virtual(p))return stat(p,st);
    int fd=open_virtual(p);if(fd<0){errno=ENOENT;return -1;}
    int rc=fstat(fd,st);if(rc==0&&lseek(fd,0,SEEK_SET)<0)rc=-1;close(fd);return rc;
}
