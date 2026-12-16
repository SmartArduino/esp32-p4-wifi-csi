#include "sd_file_service.h"
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "cJSON.h"

/* Bounded work and response per request, independent of total card file count. */
#ifndef SD_FILE_ROOT
#define SD_FILE_ROOT "/sdcard"
#endif
#define PATH_BYTES 256
#define PAGE_ITEMS 12
#define CHUNK_BYTES 3000

static bool valid_path(const char *p, bool allow_root)
{
    const size_t root = strlen(SD_FILE_ROOT);
    if (!p || strlen(p) >= PATH_BYTES || strncmp(p, SD_FILE_ROOT, root)) return false;
    if (!p[root]) return allow_root;
    if (p[root] != '/' || !p[root+1]) return false;
    const char *part = p+root+1;
    for (const char *c = part;; ++c) {
        if (*c == '\\' || (unsigned char)*c < 32) {
            if (*c) return false;
        }
        if (*c == '/' || !*c) {
            size_t n = (size_t)(c-part);
            if (!n || (n==1 && part[0]=='.') || (n==2 && !memcmp(part,"..",2))) return false;
            if (!*c) break;
            part = c+1;
        }
    }
    return true;
}

static bool number(const cJSON *obj, const char *name, double max, uint32_t *v)
{
    const cJSON *x=cJSON_GetObjectItemCaseSensitive(obj,name);
    if (!cJSON_IsNumber(x) || !isfinite(x->valuedouble) || x->valuedouble<0 ||
            x->valuedouble>max || floor(x->valuedouble)!=x->valuedouble) return false;
    *v=(uint32_t)x->valuedouble;
    return true;
}

static esp_err_t list_dir(const cJSON *req, const char *path, char *out, size_t cap)
{
    uint32_t cursor=0, limit=PAGE_ITEMS;
    if (!number(req,"cursor",UINT32_MAX,&cursor) || !number(req,"limit",PAGE_ITEMS,&limit) || !limit)
        return ESP_ERR_INVALID_ARG;
    DIR *dir=opendir(path);
    if (!dir) return ESP_FAIL;
    cJSON *result=cJSON_CreateObject(), *entries=cJSON_CreateArray();
    if (!result || !entries) { closedir(dir); cJSON_Delete(result); cJSON_Delete(entries); return ESP_ERR_NO_MEM; }
    cJSON_AddItemToObject(result,"entries",entries);
    uint32_t index=0, count=0;
    bool more=false;
    esp_err_t ret=ESP_OK;
    struct dirent *e;
    errno=0;
    while ((e=readdir(dir)) != NULL) {
        if (!strcmp(e->d_name,".") || !strcmp(e->d_name,"..")) continue;
        if (index++ < cursor) continue;
        if (count>=limit) { more=true; break; }
        char child[PATH_BYTES];
        struct stat st;
        if (snprintf(child,sizeof(child),"%s/%s",path,e->d_name)>=(int)sizeof(child) ||
                !valid_path(child,false) || stat(child,&st) ||
                (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || st.st_size<0 ||
                (S_ISREG(st.st_mode) && (uint64_t)st.st_size>UINT32_MAX)) { ret=ESP_FAIL; break; }
        cJSON *item=cJSON_CreateObject();
        if (!item) { ret=ESP_ERR_NO_MEM; break; }
        cJSON_AddStringToObject(item,"name",e->d_name);
        cJSON_AddStringToObject(item,"kind",S_ISDIR(st.st_mode)?"dir":"file");
        cJSON_AddNumberToObject(item,"size",S_ISDIR(st.st_mode)?0:(double)st.st_size);
        cJSON_AddNumberToObject(item,"mtime",(double)st.st_mtime);
        cJSON_AddItemToArray(entries,item);
        /* Names may need JSON escaping. Fit the page by encoded byte size too. */
        if (cap<256 || !cJSON_PrintPreallocated(result,out,(int)cap-128,false)) {
            cJSON_DeleteItemFromArray(entries,(int)count);
            if (!count) ret=ESP_ERR_NO_MEM;
            else more=true;
            break;
        }
        ++count;
        errno=0;
    }
    if (!e && errno) ret=ESP_FAIL;
    closedir(dir);
    cJSON_AddNumberToObject(result,"next_cursor",cursor+count);
    cJSON_AddBoolToObject(result,"has_more",more);
    if (ret==ESP_OK && !cJSON_PrintPreallocated(result,out,(int)cap,false)) ret=ESP_ERR_NO_MEM;
    cJSON_Delete(result);
    return ret;
}

static esp_err_t read_file(const cJSON *req, const char *path, uint8_t *out, size_t cap, size_t *len)
{
    uint32_t offset, length;
    if (!number(req,"offset",UINT32_MAX,&offset) || !number(req,"length",CHUNK_BYTES,&length) ||
            !length || cap<12 || length>cap-12) return ESP_ERR_INVALID_ARG;
    struct stat st;
    if (stat(path,&st) || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size>UINT32_MAX)
        return ESP_FAIL;
    uint32_t size=(uint32_t)st.st_size;
    if (size>0x7fffffffU) return ESP_ERR_NOT_SUPPORTED;
    if (offset>size) return ESP_ERR_INVALID_ARG;
    uint32_t expected_size, expected_mtime;
    if (!number(req,"size",UINT32_MAX,&expected_size) || !number(req,"mtime",UINT32_MAX,&expected_mtime) ||
            expected_size!=size || expected_mtime!=(uint32_t)st.st_mtime) return ESP_ERR_INVALID_STATE;
    if (length>size-offset) length=size-offset;
    FILE *f=fopen(path,"rb");
    if (!f) return ESP_FAIL;
    esp_err_t ret=ESP_OK;
    /* fseek uses signed long on ESP: reject unsupported offsets explicitly. */
    if ((uint64_t)offset>0x7fffffffU || fseek(f,(long)offset,SEEK_SET) || fread(out+12,1,length,f)!=length)
        ret=ESP_FAIL;
    if (fclose(f)) ret=ESP_FAIL;
    if (ret!=ESP_OK) return ret;
    for (unsigned i=0;i<4;++i) { out[i]=(uint8_t)(offset>>(i*8)); out[4+i]=(uint8_t)(size>>(i*8)); }
    out[8]=(uint8_t)length; out[9]=(uint8_t)(length>>8); out[10]=offset+length==size; out[11]=0;
    *len=12+length;
    return ESP_OK;
}

static esp_err_t delete_entry(const cJSON *req, const char *path, char *out, size_t cap)
{
    const cJSON *confirm=cJSON_GetObjectItemCaseSensitive(req,"confirm");
    const cJSON *kind=cJSON_GetObjectItemCaseSensitive(req,"kind");
    if (!cJSON_IsString(confirm) || strcmp(confirm->valuestring,"DELETE_SD_ENTRY") ||
            !cJSON_IsString(kind) || !valid_path(path,false)) return ESP_ERR_INVALID_ARG;
    struct stat st;
    if (stat(path,&st)) return ESP_FAIL;
    bool dir=S_ISDIR(st.st_mode);
    if ((dir && strcmp(kind->valuestring,"dir")) || (!dir &&
            (strcmp(kind->valuestring,"file") || !S_ISREG(st.st_mode)))) return ESP_ERR_INVALID_ARG;
    if (!dir) {
        uint32_t size, mtime;
        if (!number(req,"size",UINT32_MAX,&size) || !number(req,"mtime",UINT32_MAX,&mtime) ||
                (uint64_t)st.st_size!=size || (uint32_t)st.st_mtime!=mtime) return ESP_ERR_INVALID_STATE;
    }
    if ((dir?rmdir(path):unlink(path)) != 0) return ESP_FAIL;
    if (snprintf(out,cap,"{\"deleted\":true}")>=(int)cap) return ESP_ERR_NO_MEM;
    return ESP_OK;
}

esp_err_t sd_file_service_request(uint8_t command, const uint8_t *request, size_t request_len,
                                 uint8_t *output, size_t capacity, size_t *output_len)
{
    if (!request || !request_len || request_len>=1024 || !output || capacity<32 || !output_len)
        return ESP_ERR_INVALID_ARG;
    *output_len=0;
    char text[1024]; memcpy(text,request,request_len); text[request_len]=0;
    if (memchr(text,0,request_len)) return ESP_ERR_INVALID_ARG;
    cJSON *req=cJSON_Parse(text);
    const cJSON *p=cJSON_GetObjectItemCaseSensitive(req,"path");
    esp_err_t ret=ESP_ERR_INVALID_ARG;
    if (cJSON_IsObject(req) && cJSON_IsString(p) && valid_path(p->valuestring,command==SD_FILE_LIST)) {
        if (command==SD_FILE_LIST) ret=list_dir(req,p->valuestring,(char *)output,capacity);
        else if (command==SD_FILE_READ) ret=read_file(req,p->valuestring,output,capacity,output_len);
        else if (command==SD_FILE_DELETE) ret=delete_entry(req,p->valuestring,(char *)output,capacity);
    }
    cJSON_Delete(req);
    if (ret==ESP_OK && command!=SD_FILE_READ) *output_len=strlen((char *)output);
    return ret;
}
