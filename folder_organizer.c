

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <stdarg.h>

/* ── Platform ─────────────────────────────────────────────────────── */
#ifdef _WIN32
#  include <windows.h>
#  define PATH_SEP "\\"
#else
#  include <dirent.h>
#  include <sys/stat.h>
#  include <unistd.h>
#  define PATH_SEP "/"
#endif

#include <curl/curl.h>
#include <cjson/cJSON.h>

/* ── Constants ────────────────────────────────────────────────────── */
#define ENV_FILE        ".env"
#define API_KEY_PREFIX  "OPENROUTER_API_KEY="
#define API_URL         "https://openrouter.ai/api/v1/chat/completions"
#define HTTP_REFERER    "https://github.com/folder-organizer"
#define APP_TITLE       "Folder Organizer"
#define MAX_PATH_LEN    4096
#define MAX_FILES       1000
#define MAX_LINE        512
#define MAX_MODEL_LEN   128
#define MAX_SUMMARY     (MAX_FILES * 120 + 1024)
#define MAX_PROMPT      (MAX_FILES * 120 + 2048)
#define MAX_RESPONSE    131072
#define MAX_OFFLINE_MOVES 200

/* ── Data structures ──────────────────────────────────────────────── */
typedef struct { char *data; size_t size; } ResponseBuffer;

typedef struct {
    char name[MAX_PATH_LEN];
    char ext[64];
    int  is_dir;
    long size_bytes;
} FileEntry;

typedef enum {
    CAT_DOCUMENTS = 0,
    CAT_IMAGES,
    CAT_AUDIO,
    CAT_VIDEO,
    CAT_ARCHIVES,
    CAT_CODE,
    CAT_DATA,
    CAT_SCRIPTS,
    CAT_MISC,
    CAT_COUNT
} FileCategory;

static const char *CATEGORY_NAMES[CAT_COUNT] = {
    "documents",
    "images",
    "audio",
    "video",
    "archives",
    "code",
    "data",
    "scripts",
    "misc"
};

/* ── Free model menu ──────────────────────────────────────────────── */
static const char *FREE_MODELS[] = {
    "meta-llama/llama-3.3-8b-instruct:free",
    "mistralai/mistral-7b-instruct:free",
    "google/gemma-3-12b-it:free",
    "deepseek/deepseek-r1-distill-llama-70b:free",
    "microsoft/phi-4-reasoning:free",
    "qwen/qwen3-8b:free"
};
static const char *FREE_MODEL_LABELS[] = {
    "Meta Llama 3.3 8B        (fast, free)",
    "Mistral 7B Instruct      (fast, free)",
    "Google Gemma 3 12B       (balanced, free)",
    "DeepSeek R1 Distill 70B  (strong, free)",
    "Microsoft Phi-4          (reasoning, free)",
    "Qwen 3 8B                (fast, free)"
};
#define NUM_FREE_MODELS 6

/* ═══════════════════════════════════════════════════════════════════
   Helpers
   ═══════════════════════════════════════════════════════════════════ */

static void trim_newline(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1]=='\n'||s[n-1]=='\r'||s[n-1]==' '||s[n-1]=='\t'))
        s[--n] = '\0';
}

static void to_lower_str(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

static void get_extension(const char *name, char *out, size_t sz) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) { out[0] = '\0'; return; }
    strncpy(out, dot + 1, sz - 1);
    out[sz - 1] = '\0';
}

static void print_sep(void) {
    printf("\n%s\n",
        "─────────────────────────────────────────────────────────────");
}

static void appendf(char *out, size_t out_size, int *offset,
                    const char *fmt, ...) {
    if (*offset >= (int)out_size) return;
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(out + *offset, out_size - (size_t)*offset,
                            fmt, args);
    va_end(args);
    if (written < 0) return;
    if ((size_t)written >= out_size - (size_t)*offset) {
        *offset = (int)out_size - 1;
        out[out_size - 1] = '\0';
        return;
    }
    *offset += written;
}

/* Safe fgets wrapper — returns 1 on success, 0 on EOF/error */
static int safe_fgets(char *buf, int size, FILE *stream) {
    if (fgets(buf, size, stream)) return 1;
    buf[0] = '\0';
    return 0;
}

static const char *basename_from_path(const char *path) {
    const char *p1 = strrchr(path, '/');
    const char *p2 = strrchr(path, '\\');
    const char *p = NULL;
    if (p1 && (!p || p1 > p)) p = p1;
    if (p2 && (!p || p2 > p)) p = p2;
    return p ? p + 1 : path;
}

static int ext_in_list(const char *ext, const char * const *list, int count) {
    for (int i = 0; i < count; i++) {
        if (strcmp(ext, list[i]) == 0) return 1;
    }
    return 0;
}

static int looks_like_backup(const char *name) {
    char tmp[MAX_PATH_LEN];
    strncpy(tmp, name, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    to_lower_str(tmp);

    if (strstr(tmp, "copy") || strstr(tmp, "backup") ||
        strstr(tmp, "old") || strstr(tmp, "final") ||
        strstr(tmp, "draft") || strstr(tmp, "version")) {
        return 1;
    }

    size_t n = strlen(tmp);
    if (n > 0 && tmp[n - 1] == '~') return 1;
    if (n > 4 && strcmp(tmp + n - 4, ".bak") == 0) return 1;
    if (n > 4 && strcmp(tmp + n - 4, ".tmp") == 0) return 1;
    if (n > 4 && strcmp(tmp + n - 4, ".old") == 0) return 1;

    for (const char *p = tmp; *p; p++) {
        if (*p == 'v' && isdigit((unsigned char)p[1])) return 1;
    }

    return 0;
}

static int violates_naming(const char *name) {
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '.') continue;
        if (c == '_') continue;
        if (c == ' ') return 1;
        if (c == '-') return 1;
        if (isupper(c)) return 1;
        if (!isalnum(c)) return 1;
    }
    return 0;
}

static FileCategory category_for_entry(const FileEntry *e) {
    if (e->is_dir) return CAT_MISC;

    char ext[64];
    strncpy(ext, e->ext, sizeof(ext) - 1);
    ext[sizeof(ext) - 1] = '\0';
    to_lower_str(ext);

    static const char * const DOC_EXTS[] = {
        "txt", "md", "pdf", "doc", "docx", "rtf", "ppt", "pptx",
        "xls", "xlsx", "odt", "ods", "odp"
    };
    static const char * const IMG_EXTS[] = {
        "png", "jpg", "jpeg", "gif", "bmp", "svg", "webp", "tiff"
    };
    static const char * const AUD_EXTS[] = {
        "mp3", "wav", "flac", "aac", "ogg", "m4a"
    };
    static const char * const VID_EXTS[] = {
        "mp4", "mkv", "avi", "mov", "wmv", "webm"
    };
    static const char * const ARC_EXTS[] = {
        "zip", "rar", "7z", "tar", "gz", "bz2", "xz"
    };
    static const char * const CODE_EXTS[] = {
        "c", "h", "cpp", "hpp", "py", "java", "js", "ts", "go",
        "rs", "cs", "php", "html", "css"
    };
    static const char * const DATA_EXTS[] = {
        "csv", "tsv", "json", "xml", "yml", "yaml", "sqlite", "db"
    };
    static const char * const SCRIPT_EXTS[] = {
        "sh", "bat", "ps1"
    };

    if (ext_in_list(ext, DOC_EXTS, (int)(sizeof(DOC_EXTS) / sizeof(DOC_EXTS[0]))))
        return CAT_DOCUMENTS;
    if (ext_in_list(ext, IMG_EXTS, (int)(sizeof(IMG_EXTS) / sizeof(IMG_EXTS[0]))))
        return CAT_IMAGES;
    if (ext_in_list(ext, AUD_EXTS, (int)(sizeof(AUD_EXTS) / sizeof(AUD_EXTS[0]))))
        return CAT_AUDIO;
    if (ext_in_list(ext, VID_EXTS, (int)(sizeof(VID_EXTS) / sizeof(VID_EXTS[0]))))
        return CAT_VIDEO;
    if (ext_in_list(ext, ARC_EXTS, (int)(sizeof(ARC_EXTS) / sizeof(ARC_EXTS[0]))))
        return CAT_ARCHIVES;
    if (ext_in_list(ext, CODE_EXTS, (int)(sizeof(CODE_EXTS) / sizeof(CODE_EXTS[0]))))
        return CAT_CODE;
    if (ext_in_list(ext, DATA_EXTS, (int)(sizeof(DATA_EXTS) / sizeof(DATA_EXTS[0]))))
        return CAT_DATA;
    if (ext_in_list(ext, SCRIPT_EXTS, (int)(sizeof(SCRIPT_EXTS) / sizeof(SCRIPT_EXTS[0]))))
        return CAT_SCRIPTS;

    char tmp[MAX_PATH_LEN];
    strncpy(tmp, e->name, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    to_lower_str(tmp);
    if (strstr(tmp, "readme") || strstr(tmp, "license"))
        return CAT_DOCUMENTS;

    return CAT_MISC;
}

/* ═══════════════════════════════════════════════════════════════════
   load_api_key
   ═══════════════════════════════════════════════════════════════════ */
static int load_api_key(char *out, size_t out_size) {
    FILE *f = fopen(ENV_FILE, "r");
    if (!f) return 0;
    char line[MAX_LINE];
    while (fgets(line, sizeof(line), f)) {
        trim_newline(line);
        size_t prefix_len = strlen(API_KEY_PREFIX);
        if (strncmp(line, API_KEY_PREFIX, prefix_len) == 0) {
            const char *val = line + prefix_len;
            if (*val == '"' || *val == '\'') val++;
            strncpy(out, val, out_size - 1);
            out[out_size - 1] = '\0';
            size_t klen = strlen(out);
            if (klen > 0 && (out[klen-1]=='"' || out[klen-1]=='\''))
                out[klen-1] = '\0';
            fclose(f);
            return 1;
        }
    }
    fclose(f);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════
   scan_folder  (depth 1)
   ═══════════════════════════════════════════════════════════════════ */
#ifdef _WIN32
static int scan_folder(const char *path, FileEntry *entries, int max) {
    char pattern[MAX_PATH_LEN];
    snprintf(pattern, sizeof(pattern), "%s\\*", path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "Cannot open folder '%s' (error %lu)\n",
                path, GetLastError());
        return 0;
    }
    int count = 0;
    do {
        if (!strcmp(fd.cFileName,".") || !strcmp(fd.cFileName,"..")) continue;
        if (count >= max) break;
        strncpy(entries[count].name, fd.cFileName, MAX_PATH_LEN-1);
        entries[count].name[MAX_PATH_LEN-1] = '\0';
        entries[count].is_dir =
            (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
        if (!entries[count].is_dir) {
            LARGE_INTEGER sz;
            sz.LowPart  = fd.nFileSizeLow;
            sz.HighPart = (LONG)fd.nFileSizeHigh;
            entries[count].size_bytes = (long)sz.QuadPart;
            get_extension(fd.cFileName, entries[count].ext,
                          sizeof(entries[count].ext));
        } else {
            entries[count].size_bytes = -1;
            entries[count].ext[0] = '\0';
        }
        count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return count;
}
#else
static int scan_folder(const char *path, FileEntry *entries, int max) {
    DIR *d = opendir(path);
    if (!d) {
        fprintf(stderr, "Cannot open folder '%s': %s\n",
                path, strerror(errno));
        return 0;
    }
    struct dirent *de;
    int count = 0;
    while ((de = readdir(d)) != NULL && count < max) {
        if (!strcmp(de->d_name,".") || !strcmp(de->d_name,"..")) continue;
        strncpy(entries[count].name, de->d_name, MAX_PATH_LEN-1);
        entries[count].name[MAX_PATH_LEN-1] = '\0';
        char full[MAX_PATH_LEN];
        snprintf(full, sizeof(full)-1, "%s/%s", path, de->d_name);
        full[sizeof(full)-1] = '\0';
        struct stat st;
        if (stat(full, &st) == 0) {
            entries[count].is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
            entries[count].size_bytes =
                entries[count].is_dir ? -1 : (long)st.st_size;
        } else {
            entries[count].is_dir = 0;
            entries[count].size_bytes = -1;
        }
        if (!entries[count].is_dir)
            get_extension(de->d_name, entries[count].ext,
                          sizeof(entries[count].ext));
        else
            entries[count].ext[0] = '\0';
        count++;
    }
    closedir(d);
    return count;
}
#endif

/* ═══════════════════════════════════════════════════════════════════
   build_folder_summary
   ═══════════════════════════════════════════════════════════════════ */
static void build_folder_summary(const char *folder_path,
                                  FileEntry *entries, int count,
                                  char *out, size_t out_size,
                                  int *nfiles, int *ndirs) {
    int f = 0, d = 0;
    for (int i = 0; i < count; i++)
        entries[i].is_dir ? d++ : f++;
    if (nfiles) *nfiles = f;
    if (ndirs)  *ndirs  = d;

    int w = snprintf(out, out_size,
        "FOLDER: %s\nITEM COUNT: %d (%d files, %d directories)\n\nCONTENTS:\n",
        folder_path, count, f, d);

    for (int i = 0; i < count && w < (int)out_size - 128; i++) {
        if (entries[i].is_dir) {
            w += snprintf(out+w, out_size-w,
                "  [DIR]  %s\n", entries[i].name);
        } else {
            w += snprintf(out+w, out_size-w,
                "  [FILE] %-40s  ext=%-8s  size=%ld B\n",
                entries[i].name,
                entries[i].ext[0] ? entries[i].ext : "(none)",
                entries[i].size_bytes >= 0 ? entries[i].size_bytes : 0);
        }
    }
    if (count >= MAX_FILES)
        snprintf(out+w, out_size-w,
            "  ... (truncated at %d items)\n", MAX_FILES);
}

/* ═══════════════════════════════════════════════════════════════════
   build_prompt
   ═══════════════════════════════════════════════════════════════════ */
static void build_prompt(const char *summary, const char *task,
                          char *out, size_t out_size) {
    snprintf(out, out_size,
        "%s\n\n"
        "TASK: %s\n\n"
        "INSTRUCTIONS:\n"
        "- Show a proposed directory structure as an ASCII tree (use ├─ └─).\n"
        "- List exact shell commands (mkdir then mv, POSIX paths) to move\n"
        "  files into the new structure.\n"
        "- Flag apparent duplicates, backups, or versioned copies.\n"
        "- Recommend a naming convention and list files that violate it.\n"
        "- Keep advice specific, actionable, and concise.",
        summary, task);
}

static void build_offline_recommendation(const char *folder_path,
                                         FileEntry *entries, int count,
                                         char *out, size_t out_size) {
    int offset = 0;
    int category_counts[CAT_COUNT] = {0};
    int dir_count = 0;

    for (int i = 0; i < count; i++) {
        if (entries[i].is_dir) {
            dir_count++;
        } else {
            FileCategory cat = category_for_entry(&entries[i]);
            category_counts[cat]++;
        }
    }

    const char *root = basename_from_path(folder_path);
    if (!root || root[0] == '\0') root = folder_path;

    appendf(out, out_size, &offset,
            "Offline recommendations (no API key available).\n\n");
    appendf(out, out_size, &offset, "Proposed structure:\n");
    appendf(out, out_size, &offset, "%s/\n", root);

    int categories_with_files = 0;
    for (int i = 0; i < CAT_COUNT; i++) {
        if (category_counts[i] > 0) categories_with_files++;
    }

    const int max_dirs_in_tree = 30;
    int listed_dirs = dir_count > max_dirs_in_tree ? max_dirs_in_tree : dir_count;
    int extra_dirs = dir_count - listed_dirs;
    int child_total = categories_with_files + listed_dirs + (extra_dirs > 0 ? 1 : 0);
    int child_index = 0;

    if (child_total == 0) {
        appendf(out, out_size, &offset, "  (empty)\n");
    } else {
        for (int i = 0; i < CAT_COUNT; i++) {
            if (category_counts[i] == 0) continue;
            child_index++;
            appendf(out, out_size, &offset,
                    "  %s %s/ (%d files)\n",
                    child_index == child_total ? "└─" : "├─",
                    CATEGORY_NAMES[i], category_counts[i]);
        }

        if (listed_dirs > 0) {
            int listed = 0;
            for (int i = 0; i < count && listed < listed_dirs; i++) {
                if (!entries[i].is_dir) continue;
                child_index++;
                appendf(out, out_size, &offset,
                        "  %s %s/ (existing)\n",
                        child_index == child_total ? "└─" : "├─",
                        entries[i].name);
                listed++;
            }
        }

        if (extra_dirs > 0) {
            child_index++;
            appendf(out, out_size, &offset,
                    "  %s %d more existing folders\n",
                    child_index == child_total ? "└─" : "├─",
                    extra_dirs);
        }
    }

    appendf(out, out_size, &offset, "\nSuggested commands (POSIX):\n");
    if (categories_with_files == 0) {
        appendf(out, out_size, &offset, "  # No files to move.\n");
    } else {
        appendf(out, out_size, &offset, "  mkdir -p");
        for (int i = 0; i < CAT_COUNT; i++) {
            if (category_counts[i] == 0) continue;
            appendf(out, out_size, &offset, " %s", CATEGORY_NAMES[i]);
        }
        appendf(out, out_size, &offset, "\n");

        int move_count = 0;
        for (int i = 0; i < count; i++) {
            if (entries[i].is_dir) continue;
            FileCategory cat = category_for_entry(&entries[i]);
            appendf(out, out_size, &offset,
                    "  mv \"%s\" %s/\n",
                    entries[i].name, CATEGORY_NAMES[cat]);
            move_count++;
            if (move_count >= MAX_OFFLINE_MOVES) {
                appendf(out, out_size, &offset,
                        "  ... (truncated at %d moves)\n",
                        MAX_OFFLINE_MOVES);
                break;
            }
        }
    }

    appendf(out, out_size, &offset, "\nPossible duplicates/backups:\n");
    int dup_count = 0;
    for (int i = 0; i < count; i++) {
        if (entries[i].is_dir) continue;
        if (!looks_like_backup(entries[i].name)) continue;
        appendf(out, out_size, &offset, "  - %s\n", entries[i].name);
        dup_count++;
        if (dup_count >= 50) {
            appendf(out, out_size, &offset,
                    "  ... (truncated at 50 items)\n");
            break;
        }
    }
    if (dup_count == 0)
        appendf(out, out_size, &offset,
                "  (none detected by heuristic)\n");

    appendf(out, out_size, &offset, "\nNaming convention recommendation:\n");
    appendf(out, out_size, &offset,
            "  Use snake_case (lowercase letters, digits, underscores).\n");
    int bad_count = 0;
    for (int i = 0; i < count; i++) {
        if (entries[i].is_dir) continue;
        if (!violates_naming(entries[i].name)) continue;
        appendf(out, out_size, &offset, "  - %s\n", entries[i].name);
        bad_count++;
        if (bad_count >= 50) {
            appendf(out, out_size, &offset,
                    "  ... (truncated at 50 items)\n");
            break;
        }
    }
    if (bad_count == 0)
        appendf(out, out_size, &offset,
                "  (all file names look consistent)\n");
}

/* ═══════════════════════════════════════════════════════════════════
   libcurl write callback
   ═══════════════════════════════════════════════════════════════════ */
static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *userp) {
    size_t total = size * nmemb;
    ResponseBuffer *rb = (ResponseBuffer *)userp;
    char *tmp = realloc(rb->data, rb->size + total + 1);
    if (!tmp) return 0;
    rb->data = tmp;
    memcpy(rb->data + rb->size, ptr, total);
    rb->size += total;
    rb->data[rb->size] = '\0';
    return total;
}

/* ═══════════════════════════════════════════════════════════════════
   call_openrouter
   ═══════════════════════════════════════════════════════════════════ */
static int call_openrouter(const char *api_key, const char *model,
                            const char *prompt_text,
                            char *resp_out, size_t resp_size) {
    CURL *curl = curl_easy_init();
    if (!curl) { fprintf(stderr, "curl_easy_init failed\n"); return 0; }

    /* JSON body */
    cJSON *root = cJSON_CreateObject();
    cJSON *msgs = cJSON_CreateArray();

    cJSON *sys = cJSON_CreateObject();
    cJSON_AddStringToObject(sys, "role", "system");
    cJSON_AddStringToObject(sys, "content",
        "You are an expert file-system organiser. "
        "Analyse the folder listing and give clear, actionable recommendations. "
        "Always include an ASCII directory tree and exact shell commands.");
    cJSON_AddItemToArray(msgs, sys);

    cJSON *usr = cJSON_CreateObject();
    cJSON_AddStringToObject(usr, "role", "user");
    cJSON_AddStringToObject(usr, "content", prompt_text);
    cJSON_AddItemToArray(msgs, usr);

    cJSON_AddStringToObject(root, "model", model);
    cJSON_AddNumberToObject(root, "max_tokens", 2048);
    cJSON_AddItemToObject(root, "messages", msgs);

    char *body = cJSON_Print(root);
    cJSON_Delete(root);
    if (!body) { curl_easy_cleanup(curl); return 0; }

    /* Headers */
    char auth_hdr[300];
    snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Bearer %s", api_key);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, auth_hdr);
    headers = curl_slist_append(headers, "HTTP-Referer: " HTTP_REFERER);
    headers = curl_slist_append(headers, "X-Title: " APP_TITLE);

    ResponseBuffer rb = { malloc(1), 0 };
    if (!rb.data) { free(body); curl_easy_cleanup(curl); return 0; }
    rb.data[0] = '\0';

    curl_easy_setopt(curl, CURLOPT_URL, API_URL);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &rb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 90L);

    CURLcode res = curl_easy_perform(curl);
    int success = 0;

    if (res != CURLE_OK) {
        fprintf(stderr, "Network error: %s\n", curl_easy_strerror(res));
    } else {
        cJSON *json = cJSON_Parse(rb.data);
        if (json) {
            /* OpenAI-compatible: choices[0].message.content */
            cJSON *choices = cJSON_GetObjectItem(json, "choices");
            if (cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0) {
                cJSON *msg = cJSON_GetObjectItem(
                    cJSON_GetArrayItem(choices, 0), "message");
                cJSON *content = cJSON_GetObjectItem(msg, "content");
                if (cJSON_IsString(content)) {
                    strncpy(resp_out, content->valuestring, resp_size - 1);
                    resp_out[resp_size - 1] = '\0';
                    success = 1;
                }
            }
            if (!success) {
                cJSON *err  = cJSON_GetObjectItem(json, "error");
                cJSON *emsg = err ? cJSON_GetObjectItem(err, "message") : NULL;
                fprintf(stderr, "API error: %s\n",
                    cJSON_IsString(emsg) ? emsg->valuestring : rb.data);
            }
            cJSON_Delete(json);
        } else {
            fprintf(stderr, "JSON parse failed. Raw:\n%s\n", rb.data);
        }
    }

    free(body);
    free(rb.data);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return success;
}

/* ═══════════════════════════════════════════════════════════════════
   save_report
   ═══════════════════════════════════════════════════════════════════ */
static void save_report(const char *folder_path, const char *model,
                         const char *summary, const char *ai_resp) {
    char filename[256];
    printf("Output filename [organisation_report.txt]: ");
    fflush(stdout);
    safe_fgets(filename, (int)sizeof(filename), stdin);
    trim_newline(filename);
    if (strlen(filename) == 0)
        strncpy(filename, "organisation_report.txt", sizeof(filename)-1);

    FILE *f = fopen(filename, "w");
    if (!f) {
        fprintf(stderr, "Cannot write '%s': %s\n", filename, strerror(errno));
        return;
    }
    fprintf(f, "Folder Organisation Report\n==========================\n\n");
    fprintf(f, "Folder : %s\n", folder_path);
    fprintf(f, "Model  : %s\n\n", model);
    fprintf(f, "--- Folder Listing ---\n%s\n\n", summary);
    fprintf(f, "--- AI Recommendations ---\n%s\n", ai_resp);
    fclose(f);
    printf("Report saved to '%s'\n", filename);
}

/* ═══════════════════════════════════════════════════════════════════
   main
   ═══════════════════════════════════════════════════════════════════ */
int main(void) {
    printf("\n");
    printf("  ┌──────────────────────────────────────────────┐\n");
    printf("  │  AI Folder Organizer  •  OpenRouter Edition  │\n");
    printf("  │  Free models: Llama · Mistral · Gemma · …    │\n");
    printf("  └──────────────────────────────────────────────┘\n\n");

    /* 1. API key */
    char api_key[256] = {0};
    int use_ai = load_api_key(api_key, sizeof(api_key));
    if (!use_ai) {
        fprintf(stderr,
            "WARNING: OPENROUTER_API_KEY not found.\n"
            "Continuing in offline mode with heuristic recommendations.\n"
            "(To enable AI, create a '.env' with OPENROUTER_API_KEY=sk-or-v1-...)\n\n");
    } else {
        printf("API key loaded.\n\n");
    }

    char model[MAX_MODEL_LEN];
    model[0] = '\0';

    /* 2. Model selection */
    if (use_ai) {
        printf("Select AI model:\n");
        for (int i = 0; i < NUM_FREE_MODELS; i++)
            printf("  %d. %s\n", i+1, FREE_MODEL_LABELS[i]);
        printf("  %d. Enter a custom model ID\n", NUM_FREE_MODELS+1);
        printf("\nYour choice [1]: ");
        fflush(stdout);

        char buf[64];
        safe_fgets(buf, (int)sizeof(buf), stdin);
        int mc = atoi(buf);
        if (mc < 1 || mc > NUM_FREE_MODELS+1) mc = 1;

        if (mc == NUM_FREE_MODELS+1) {
            printf("Enter model ID: ");
            fflush(stdout);
            safe_fgets(model, (int)sizeof(model), stdin);
            trim_newline(model);
            if (strlen(model) == 0)
                strncpy(model, FREE_MODELS[0], sizeof(model)-1);
        } else {
            strncpy(model, FREE_MODELS[mc-1], sizeof(model)-1);
        }
        model[sizeof(model)-1] = '\0';
        printf("\nUsing model: %s\n", model);
    } else {
        strncpy(model, "offline-heuristics", sizeof(model) - 1);
        model[sizeof(model) - 1] = '\0';
    }

    /* 3. Folder path */
    print_sep();
    printf("\nEnter folder path to analyse: ");
    fflush(stdout);
    char folder_path[MAX_PATH_LEN];
    if (!safe_fgets(folder_path, (int)sizeof(folder_path), stdin)) {
        fprintf(stderr, "Failed to read folder path.\n");
        return 1;
    }
    trim_newline(folder_path);
    if (strlen(folder_path) == 0) {
        fprintf(stderr, "No folder path entered.\n");
        return 1;
    }

    /* 4. Scan */
    printf("\nScanning '%s' ...\n", folder_path);
    FileEntry *entries = calloc(MAX_FILES, sizeof(FileEntry));
    if (!entries) { fprintf(stderr, "Out of memory.\n"); return 1; }

    int count = scan_folder(folder_path, entries, MAX_FILES);
    if (count == 0) {
        fprintf(stderr,
            "Folder is empty, does not exist, or cannot be read.\n");
        free(entries);
        return 1;
    }

    int nfiles = 0, ndirs = 0;
    char *summary = malloc(MAX_SUMMARY);
    if (!summary) { free(entries); return 1; }
    build_folder_summary(folder_path, entries, count,
                          summary, MAX_SUMMARY, &nfiles, &ndirs);

    print_sep();
    printf("\nFolder contents (%d items — %d files, %d dirs):\n\n",
           count, nfiles, ndirs);
    printf("%s", summary);
    if (count >= MAX_FILES)
        printf("  [listing capped at %d items]\n", MAX_FILES);

    /* 5. Task menu */
    print_sep();
    printf("\nWhat should AI help with?\n\n"
           "  1. Suggest a subfolder structure\n"
           "  2. Identify duplicate / redundant files\n"
           "  3. Recommend a naming convention\n"
           "  4. Full organisation audit  (all of the above)\n"
           "  5. Custom question\n\n"
           "Your choice [1-5]: ");
    fflush(stdout);

    char tbuf[16];
    safe_fgets(tbuf, (int)sizeof(tbuf), stdin);
    int tc = atoi(tbuf);

    const char *task_str = NULL;
    char custom_q[512] = {0};
    switch (tc) {
        case 1:
            task_str = "Suggest a clean subfolder structure, grouping related "
                       "files under clearly named directories.";
            break;
        case 2:
            task_str = "Identify files that look like duplicates, backups, or "
                       "versioned copies. Explain why each may be redundant.";
            break;
        case 3:
            task_str = "Recommend a consistent naming convention (snake_case, "
                       "kebab-case, etc.) and list files that violate it with "
                       "suggested renames.";
            break;
        case 4:
            task_str = "Perform a full organisation audit: (1) suggest a "
                       "subfolder structure, (2) flag duplicates/redundant "
                       "files, (3) recommend a naming convention with "
                       "violation list.";
            break;
        default:
            printf("Enter your question: ");
            fflush(stdout);
            safe_fgets(custom_q, (int)sizeof(custom_q), stdin);
            trim_newline(custom_q);
            task_str = strlen(custom_q) > 0
                       ? custom_q
                       : "Give general advice on better organising this folder.";
            break;
    }

    /* 6. Build prompt and call API (or fallback to offline) */
    char *prompt_text = NULL;
    if (use_ai) {
        prompt_text = malloc(MAX_PROMPT);
        if (!prompt_text) { free(summary); free(entries); return 1; }
        build_prompt(summary, task_str, prompt_text, MAX_PROMPT);

        print_sep();
        printf("\nContacting OpenRouter (%s) ...\n"
               "(free models may take a few seconds)\n\n", model);
        fflush(stdout);
    } else {
        print_sep();
        printf("\nGenerating offline recommendations ...\n\n");
        fflush(stdout);
    }

    char *ai_resp = malloc(MAX_RESPONSE);
    if (!ai_resp) {
        free(prompt_text);
        free(summary);
        free(entries);
        return 1;
    }
    ai_resp[0] = '\0';

    if (use_ai) {
        if (!call_openrouter(api_key, model, prompt_text,
                              ai_resp, MAX_RESPONSE)) {
            fprintf(stderr, "Failed to get AI response. Using offline mode.\n");
            strncpy(model, "offline-heuristics", sizeof(model) - 1);
            model[sizeof(model) - 1] = '\0';
            build_offline_recommendation(folder_path, entries, count,
                                         ai_resp, MAX_RESPONSE);
        }
    } else {
        build_offline_recommendation(folder_path, entries, count,
                                     ai_resp, MAX_RESPONSE);
    }

    /* 7. Print */
    print_sep();
    printf("\nRecommendations  [%s]\n\n", model);
    printf("%s\n", ai_resp);
    print_sep();

    /* 8. Save? */
    printf("\nSave report to a file? (y/n): ");
    fflush(stdout);
    char sbuf[8];
    safe_fgets(sbuf, (int)sizeof(sbuf), stdin);
    if (sbuf[0] == 'y' || sbuf[0] == 'Y')
        save_report(folder_path, model, summary, ai_resp);

cleanup:
    free(ai_resp);
    free(prompt_text);
    free(summary);
    free(entries);
    printf("\nDone. Goodbye!\n\n");
    return 0;
}