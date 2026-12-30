#define _POSIX_C_SOURCE 200809L
#include "tensor.h"
#include "gc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <math.h>
#include <limits.h>

typedef struct {
    char* data;
    size_t len;
    size_t cap;
    bool failed;
} StrBuf;

static bool sb_reserve(StrBuf* sb, size_t extra) {
    if (sb->failed) return false;
    if (sb->len == SIZE_MAX || extra > SIZE_MAX - sb->len - 1) {
        sb->failed = true;
        return false;
    }
    size_t needed = sb->len + extra + 1;
    if (needed <= sb->cap) return true;
    size_t new_cap = sb->cap ? sb->cap : 128;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    char* next = (char*)realloc(sb->data, new_cap);
    if (!next) {
        sb->failed = true;
        return false;
    }
    sb->data = next;
    sb->cap = new_cap;
    return true;
}

static bool sb_append_n(StrBuf* sb, const char* s, size_t n) {
    if (!s || n == 0) {
        if (!sb->failed && !sb->data) {
            if (!sb_reserve(sb, 0)) return false;
            sb->data[0] = '\0';
        }
        return !sb->failed;
    }
    if (!sb_reserve(sb, n)) return false;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return true;
}

static bool sb_append(StrBuf* sb, const char* s) {
    return sb_append_n(sb, s, s ? strlen(s) : 0);
}

static bool sb_appendf(StrBuf* sb, const char* fmt, ...) {
    if (sb->failed) return false;
    va_list args;
    va_start(args, fmt);
    va_list args_copy;
    va_copy(args_copy, args);
    int n = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (n < 0) {
        va_end(args_copy);
        sb->failed = true;
        return false;
    }
    if (!sb_reserve(sb, (size_t)n)) {
        va_end(args_copy);
        return false;
    }
    int written = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, args_copy);
    va_end(args_copy);
    if (written < 0 || (size_t)written > sb->cap - sb->len - 1) {
        sb->failed = true;
        return false;
    }
    sb->len += (size_t)written;
    sb->data[sb->len] = '\0';
    return true;
}

static void sb_free(StrBuf* sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    sb->failed = false;
}

#ifdef USE_CUDA
#include "gpu_cuda.h"
#else
static inline bool gpu_cuda_is_available(void) { return false; }
static inline const char* gpu_cuda_device_name(void) { return "CPU (CUDA compiled out)"; }
static inline int gpu_cuda_device_count(void) { return 0; }
static inline void gpu_cuda_memory_info(size_t* f, size_t* t) { if(f)*f=0; if(t)*t=0; }
static inline float* gpu_cuda_alloc(size_t e) { (void)e; return NULL; }
static inline void gpu_cuda_free(float* p) { (void)p; }
static inline void gpu_cuda_memcpy_h2d(float* d, const float* s, size_t e) { (void)d; (void)s; (void)e; }
static inline void gpu_cuda_memcpy_d2h(float* d, const float* s, size_t e) { (void)d; (void)s; (void)e; }
static inline void gpu_cuda_fill(float* d, float v, int n) { (void)d; (void)v; (void)n; }
static inline void gpu_cuda_matmul(const float* A, const float* B, float* C, int M, int K, int N) { (void)A;(void)B;(void)C;(void)M;(void)K;(void)N; }
static inline void gpu_cuda_add(const float* A, const float* B, float* C, int n) { (void)A;(void)B;(void)C;(void)n; }
static inline void gpu_cuda_sub(const float* A, const float* B, float* C, int n) { (void)A;(void)B;(void)C;(void)n; }
static inline void gpu_cuda_mul(const float* A, const float* B, float* C, int n) { (void)A;(void)B;(void)C;(void)n; }
static inline void gpu_cuda_scale(const float* A, float s, float* C, int n) { (void)A;(void)s;(void)C;(void)n; }
static inline void gpu_cuda_relu(const float* A, float* C, int n) { (void)A;(void)C;(void)n; }
static inline void gpu_cuda_sigmoid(const float* A, float* C, int n) { (void)A;(void)C;(void)n; }
static inline float gpu_cuda_sum(const float* A, int n) { (void)A;(void)n; return 0.0f; }
static inline void gpu_cuda_synchronize(void) {}
#endif

ObjTensor* new_tensor(int rows, int cols, TensorDevice device) {
    if (rows <= 0) rows = 1;
    if (cols <= 0) cols = 1;

    size_t total = (size_t)rows * (size_t)cols;
    if (total > (size_t)INT_MAX) {
        fprintf(stderr, "CicekliScript Tensor Hatası: Tensor boyutu (%d x %d) taşma sınırını aşıyor, [1, 1] olarak sınırlandırıldı.\n",
                rows, cols);
        rows = 1;
        cols = 1;
        total = 1;
    }

    ObjTensor* t = (ObjTensor*)gc_allocate(sizeof(ObjTensor), OBJ_TENSOR);
    t->rows = rows;
    t->cols = cols;
    t->total_elements = (int)total;
    t->device = device;
    t->data = (float*)calloc(total, sizeof(float));
    if (!t->data) {
        fprintf(stderr, "CicekliScript Bellek Hatası: Tensor için bellek ayrılamadı!\n");
        exit(1);
    }
    t->cuda_data = NULL;

    if (device == DEVICE_CUDA) {
        if (gpu_cuda_is_available()) {
            t->cuda_data = gpu_cuda_alloc(total);
            if (!t->cuda_data) {
                t->device = DEVICE_CPU;
            }
        } else {
            // Fallback to CPU if CUDA requested but not available
            t->device = DEVICE_CPU;
        }
    }

    return t;
}

void tensor_free_data(ObjTensor* t) {
    if (!t) return;
    if (t->data) {
        free(t->data);
        t->data = NULL;
    }
    if (t->cuda_data) {
        gpu_cuda_free(t->cuda_data);
        t->cuda_data = NULL;
    }
}

// Ensure host data is up to date (sync from CUDA if needed)
static void tensor_sync_to_host(ObjTensor* t) {
    if (!t) return;
    if (t->device == DEVICE_CUDA && t->cuda_data && t->total_elements > 0) {
        if (!t->data) {
            t->data = (float*)malloc((size_t)t->total_elements * sizeof(float));
            if (!t->data) {
                fprintf(stderr, "CicekliScript Bellek Hatası: Tensor verisi host belleğe kopyalanamadı!\n");
                return;
            }
        }
        gpu_cuda_memcpy_d2h(t->data, t->cuda_data, (size_t)t->total_elements);
    }
}

// Convert tensor to string for print / REPL
char* tensor_to_string(ObjTensor* t) {
    if (!t) return strdup("tensor(null)");
    tensor_sync_to_host(t);

    StrBuf sb = {0};
    sb_append(&sb, "tensor([");

    for (int r = 0; r < t->rows && !sb.failed; r++) {
        if (t->rows > 1) {
            sb_append(&sb, "\n  [");
        }
        for (int c = 0; c < t->cols && !sb.failed; c++) {
            float val = t->data ? t->data[(size_t)r * (size_t)t->cols + (size_t)c] : 0.0f;
            sb_appendf(&sb, c == 0 ? "%.4f" : ", %.4f", val);
        }
        if (t->rows > 1) {
            sb_append(&sb, "]");
        }
    }

    if (t->rows > 1) {
        sb_appendf(&sb, "\n], shape=[%d, %d], device='%s')",
                   t->rows, t->cols, t->device == DEVICE_CUDA ? "cuda:0" : "cpu");
    } else {
        sb_appendf(&sb, "], shape=[%d, %d], device='%s')",
                   t->rows, t->cols, t->device == DEVICE_CUDA ? "cuda:0" : "cpu");
    }

    if (sb.failed) {
        sb_free(&sb);
        return strdup("tensor(<oom>)");
    }
    return sb.data;
}

// ============================================================================
// Tensor Factory Built-ins
// ============================================================================

// cicekli.tensor(liste_veya_sayilar, [shape=[rows, cols]], [device="cpu"/"cuda"])
Value native_tensor_create(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)line;
    if (argc < 1) {
        return make_obj((Obj*)new_tensor(1, 1, DEVICE_CPU));
    }

    TensorDevice dev = DEVICE_CPU;
    int rows = 1;
    int cols = 1;

    // Check device from last argument if string
    if (argc >= 2 && is_string(args[argc - 1])) {
        const char* dev_str = as_string(args[argc - 1])->chars;
        if (strcmp(dev_str, "cuda") == 0 || strcmp(dev_str, "gpu") == 0) {
            dev = DEVICE_CUDA;
        }
    }

    // Check shape from args[1] if list
    if (argc >= 2 && is_list(args[1])) {
        ObjList* sh = as_list(args[1]);
        if (sh->count >= 1 && is_number(sh->items[0])) rows = (int)as_number(sh->items[0]);
        if (sh->count >= 2 && is_number(sh->items[1])) cols = (int)as_number(sh->items[1]);
    }

    // If 1st arg is a nested list: e.g. [[1, 2], [3, 4]]
    if (is_list(args[0])) {
        ObjList* outer = as_list(args[0]);
        if (outer->count > 0 && is_list(outer->items[0])) {
            rows = (outer->count <= (size_t)INT_MAX) ? (int)outer->count : INT_MAX;
            size_t first_cols = as_list(outer->items[0])->count;
            cols = (first_cols <= (size_t)INT_MAX) ? (int)first_cols : INT_MAX;
            ObjTensor* t = new_tensor(rows, cols, dev);
            size_t total = (size_t)t->total_elements;
            float* host = (float*)calloc(total, sizeof(float));
            if (!host) {
                fprintf(stderr, "CicekliScript Bellek Hatası: Tensor oluşturulamadı!\n");
                exit(1);
            }

            size_t copy_rows = (outer->count < (size_t)t->rows) ? outer->count : (size_t)t->rows;
            for (size_t r = 0; r < copy_rows; r++) {
                if (!is_list(outer->items[r])) {
                    continue; // Non-list row elements stay zero-initialized
                }
                ObjList* inner = as_list(outer->items[r]);
                size_t copy_cols = (inner->count < (size_t)t->cols) ? inner->count : (size_t)t->cols;
                for (size_t c = 0; c < copy_cols; c++) {
                    if (is_number(inner->items[c])) {
                        host[r * (size_t)t->cols + c] = (float)as_number(inner->items[c]);
                    }
                }
            }
            if (t->device == DEVICE_CUDA && t->cuda_data) {
                gpu_cuda_memcpy_h2d(t->cuda_data, host, total);
            } else {
                memcpy(t->data, host, total * sizeof(float));
            }
            free(host);
            return make_obj((Obj*)t);
        } else {
            // Flat list: [1, 2, 3, 4]
            size_t count = outer->count;
            if (rows <= 0 || cols <= 0 || (size_t)rows * (size_t)cols != count) {
                rows = 1;
                cols = (count <= (size_t)INT_MAX) ? (int)count : INT_MAX;
            }
            ObjTensor* t = new_tensor(rows, cols, dev);
            size_t total = (size_t)t->total_elements;
            float* host = (float*)calloc(total, sizeof(float));
            if (!host) {
                fprintf(stderr, "CicekliScript Bellek Hatası: Tensor oluşturulamadı!\n");
                exit(1);
            }
            size_t copy_count = (count < total) ? count : total;
            for (size_t i = 0; i < copy_count; i++) {
                if (is_number(outer->items[i])) {
                    host[i] = (float)as_number(outer->items[i]);
                }
            }
            if (t->device == DEVICE_CUDA && t->cuda_data) {
                gpu_cuda_memcpy_h2d(t->cuda_data, host, total);
            } else {
                memcpy(t->data, host, total * sizeof(float));
            }
            free(host);
            return make_obj((Obj*)t);
        }
    }

    // Default 1x1 tensor from number
    if (is_number(args[0])) {
        ObjTensor* t = new_tensor(1, 1, dev);
        float val = (float)as_number(args[0]);
        if (dev == DEVICE_CUDA && t->cuda_data) {
            gpu_cuda_memcpy_h2d(t->cuda_data, &val, 1);
        } else {
            t->data[0] = val;
        }
        return make_obj((Obj*)t);
    }

    return make_obj((Obj*)new_tensor(rows, cols, dev));
}

static int clamp_dim(double d) {
    if (!isfinite(d) || d <= 0.0) return 1;
    if (d >= (double)INT_MAX) return INT_MAX;
    return (int)d;
}

// cicekli.randn(rows, cols, [device="cpu"/"cuda"])
Value native_tensor_randn(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)line;
    int rows = 1, cols = 1;
    TensorDevice dev = DEVICE_CPU;

    if (argc >= 1 && is_number(args[0])) rows = clamp_dim(as_number(args[0]));
    if (argc >= 2 && is_number(args[1])) cols = clamp_dim(as_number(args[1]));
    if (argc >= 3 && is_string(args[2])) {
        if (strcmp(as_string(args[2])->chars, "cuda") == 0 || strcmp(as_string(args[2])->chars, "gpu") == 0) {
            dev = DEVICE_CUDA;
        }
    }

    ObjTensor* t = new_tensor(rows, cols, dev);
    size_t total = (size_t)t->total_elements;
    float* host = (float*)malloc(total * sizeof(float));
    if (!host) {
        fprintf(stderr, "CicekliScript Bellek Hatası: Tensor oluşturulamadı!\n");
        exit(1);
    }

    // Box-Muller standard normal distribution
    for (size_t i = 0; i < total; i++) {
        float u1 = ((float)rand() + 1.0f) / ((float)RAND_MAX + 2.0f);
        float u2 = ((float)rand() + 1.0f) / ((float)RAND_MAX + 2.0f);
        host[i] = sqrtf(-2.0f * logf(u1)) * cosf(2.0f * 3.14159265f * u2);
    }

    if (t->device == DEVICE_CUDA && t->cuda_data) {
        gpu_cuda_memcpy_h2d(t->cuda_data, host, total);
    } else {
        memcpy(t->data, host, total * sizeof(float));
    }
    free(host);

    return make_obj((Obj*)t);
}

// cicekli.zeros(rows, cols, [device])
Value native_tensor_zeros(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)line;
    int rows = 1, cols = 1;
    TensorDevice dev = DEVICE_CPU;
    if (argc >= 1 && is_number(args[0])) rows = clamp_dim(as_number(args[0]));
    if (argc >= 2 && is_number(args[1])) cols = clamp_dim(as_number(args[1]));
    if (argc >= 3 && is_string(args[2])) {
        if (strcmp(as_string(args[2])->chars, "cuda") == 0) dev = DEVICE_CUDA;
    }
    return make_obj((Obj*)new_tensor(rows, cols, dev));
}

// cicekli.ones(rows, cols, [device])
Value native_tensor_ones(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)line;
    int rows = 1, cols = 1;
    TensorDevice dev = DEVICE_CPU;
    if (argc >= 1 && is_number(args[0])) rows = clamp_dim(as_number(args[0]));
    if (argc >= 2 && is_number(args[1])) cols = clamp_dim(as_number(args[1]));
    if (argc >= 3 && is_string(args[2])) {
        if (strcmp(as_string(args[2])->chars, "cuda") == 0) dev = DEVICE_CUDA;
    }
    ObjTensor* t = new_tensor(rows, cols, dev);
    int total = t->total_elements;
    if (t->device == DEVICE_CUDA && t->cuda_data) {
        gpu_cuda_fill(t->cuda_data, 1.0f, total);
    } else {
        for (int i = 0; i < total; i++) t->data[i] = 1.0f;
    }
    return make_obj((Obj*)t);
}

// ============================================================================
// CUDA Subsystem Query Built-ins
// ============================================================================

Value native_cuda_is_available(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)argc; (void)args; (void)line;
    return make_bool(gpu_cuda_is_available());
}

Value native_cuda_device_name(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)argc; (void)args; (void)line;
    return make_obj((Obj*)copy_string(gpu_cuda_device_name()));
}

Value native_cuda_device_count(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)argc; (void)args; (void)line;
    return make_number(gpu_cuda_device_count());
}

Value native_cuda_memory_info(Value self, size_t argc, Value* args, int line) {
    (void)self; (void)argc; (void)args; (void)line;
    size_t free_b = 0, total_b = 0;
    gpu_cuda_memory_info(&free_b, &total_b);

    ObjMap* map = new_map();
    map_set(map, "free_mb", make_number((double)(free_b / (1024 * 1024))));
    map_set(map, "total_mb", make_number((double)(total_b / (1024 * 1024))));
    map_set(map, "free_bytes", make_number((double)free_b));
    map_set(map, "total_bytes", make_number((double)total_b));
    return make_obj((Obj*)map);
}

// ============================================================================
// Tensor Instance Methods
// ============================================================================

// tensor.to("cuda" / "cpu")
static Value method_tensor_to(Value self, size_t argc, Value* args, int line) {
    (void)line;
    if (!is_tensor(self) || argc < 1 || !is_string(args[0])) return self;
    ObjTensor* src = (ObjTensor*)self.as.obj;
    const char* target = as_string(args[0])->chars;

    if (strcmp(target, "cuda") == 0 || strcmp(target, "gpu") == 0) {
        if (src->device == DEVICE_CUDA) return self;
        if (!gpu_cuda_is_available()) return self;

        ObjTensor* dst = new_tensor(src->rows, src->cols, DEVICE_CUDA);
        if (dst->device != DEVICE_CUDA || !dst->cuda_data) {
            if (src->data && dst->data) {
                memcpy(dst->data, src->data, (size_t)src->total_elements * sizeof(float));
            }
            return make_obj((Obj*)dst);
        }
        if (src->data) {
            gpu_cuda_memcpy_h2d(dst->cuda_data, src->data, (size_t)src->total_elements);
        }
        return make_obj((Obj*)dst);
    } else if (strcmp(target, "cpu") == 0) {
        if (src->device == DEVICE_CPU) return self;
        ObjTensor* dst = new_tensor(src->rows, src->cols, DEVICE_CPU);
        if (src->cuda_data && dst->data) {
            gpu_cuda_memcpy_d2h(dst->data, src->cuda_data, src->total_elements);
        }
        return make_obj((Obj*)dst);
    }
    return self;
}

static Value method_tensor_cuda(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    Value dev = make_obj((Obj*)copy_string("cuda"));
    return method_tensor_to(self, 1, &dev, line);
}

static Value method_tensor_cpu(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    Value dev = make_obj((Obj*)copy_string("cpu"));
    return method_tensor_to(self, 1, &dev, line);
}

// tensor.matmul(other)
static Value method_tensor_matmul(Value self, size_t argc, Value* args, int line) {
    (void)line;
    if (!is_tensor(self) || argc < 1 || !is_tensor(args[0])) return make_null();
    ObjTensor* A = (ObjTensor*)self.as.obj;
    ObjTensor* B = (ObjTensor*)args[0].as.obj;

    if (A->cols != B->rows) {
        fprintf(stderr, "Matmul boyut uyuşmazlığı: [%d, %d] x [%d, %d] çarpılamaz!\n",
                A->rows, A->cols, B->rows, B->cols);
        return make_null();
    }

    int M = A->rows;
    int K = A->cols;
    int N = B->cols;

    TensorDevice dev = (A->device == DEVICE_CUDA || B->device == DEVICE_CUDA) ? DEVICE_CUDA : DEVICE_CPU;
    if (dev == DEVICE_CUDA && !gpu_cuda_is_available()) dev = DEVICE_CPU;

    ObjTensor* C = new_tensor(M, N, dev);

    if (dev == DEVICE_CUDA && C->device == DEVICE_CUDA && C->cuda_data) {
        // If one is on CPU, transfer to CUDA
        float* d_A = A->cuda_data;
        float* d_B = B->cuda_data;
        bool free_a = false, free_b = false;

        if (!d_A && A->data) {
            d_A = gpu_cuda_alloc((size_t)A->total_elements);
            if (d_A) {
                gpu_cuda_memcpy_h2d(d_A, A->data, (size_t)A->total_elements);
                free_a = true;
            }
        }
        if (!d_B && B->data) {
            d_B = gpu_cuda_alloc((size_t)B->total_elements);
            if (d_B) {
                gpu_cuda_memcpy_h2d(d_B, B->data, (size_t)B->total_elements);
                free_b = true;
            }
        }

        if (d_A && d_B) {
            gpu_cuda_matmul(d_A, d_B, C->cuda_data, M, K, N);
            gpu_cuda_synchronize();
        } else {
            if (free_a) gpu_cuda_free(d_A);
            if (free_b) gpu_cuda_free(d_B);
            fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası: CUDA matmul için GPU belleği ayrılamadı!\n");
            return make_null();
        }

        if (free_a) gpu_cuda_free(d_A);
        if (free_b) gpu_cuda_free(d_B);
    } else {
        // CPU Matrix Multiplication
        tensor_sync_to_host(A);
        tensor_sync_to_host(B);
        for (int i = 0; i < M; i++) {
            for (int j = 0; j < N; j++) {
                float sum = 0.0f;
                for (int k = 0; k < K; k++) {
                    sum += A->data[(size_t)i * (size_t)K + (size_t)k] *
                           B->data[(size_t)k * (size_t)N + (size_t)j];
                }
                C->data[(size_t)i * (size_t)N + (size_t)j] = sum;
            }
        }
    }

    return make_obj((Obj*)C);
}

// Element-wise arithmetic
typedef enum {
    TENSOR_OP_ADD,
    TENSOR_OP_SUB,
    TENSOR_OP_MUL
} TensorBinaryOp;

static const char* tensor_op_symbol(TensorBinaryOp op) {
    switch (op) {
        case TENSOR_OP_ADD: return "+";
        case TENSOR_OP_SUB: return "-";
        case TENSOR_OP_MUL: return "*";
    }
    return "?";
}

static Value tensor_binary_op(Value self, size_t argc, Value* args, int line, TensorBinaryOp op) {
    if (!is_tensor(self) || argc < 1) return make_null();
    ObjTensor* A = (ObjTensor*)self.as.obj;

    if (is_number(args[0])) {
        float s = (float)as_number(args[0]);
        if (A->device == DEVICE_CUDA && (!gpu_cuda_is_available() || A->cuda_data == NULL)) {
            fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): CUDA tensor verisi geçersiz (cuda_data == NULL) veya GPU kullanılamıyor!\n",
                    line);
            return make_null();
        }

        ObjTensor* C = new_tensor(A->rows, A->cols, A->device);
        if (A->device == DEVICE_CUDA) {
            if (C->device != DEVICE_CUDA || C->cuda_data == NULL) {
                fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): CUDA sonuç tensorü için GPU belleği ayrılamadı!\n",
                        line);
                return make_null();
            }
            if (op == TENSOR_OP_MUL) {
                gpu_cuda_scale(A->cuda_data, s, C->cuda_data, A->total_elements);
                return make_obj((Obj*)C);
            }
        }

        tensor_sync_to_host(A);
        for (int i = 0; i < A->total_elements; i++) {
            float a = A->data[i];
            if (op == TENSOR_OP_ADD) C->data[i] = a + s;
            else if (op == TENSOR_OP_SUB) C->data[i] = a - s;
            else C->data[i] = a * s;
        }
        if (A->device == DEVICE_CUDA) {
            gpu_cuda_memcpy_h2d(C->cuda_data, C->data, (size_t)A->total_elements);
        }
        return make_obj((Obj*)C);
    }

    if (!is_tensor(args[0])) {
        fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): Tensor '%s' işlemi sayı veya tensor bekler!\n",
                line, tensor_op_symbol(op));
        return make_null();
    }

    ObjTensor* B = (ObjTensor*)args[0].as.obj;

    if (A->rows != B->rows || A->cols != B->cols) {
        fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): Tensor boyut uyuşmazlığı: [%d, %d] %s [%d, %d]\n",
                line, A->rows, A->cols, tensor_op_symbol(op), B->rows, B->cols);
        return make_null();
    }

    if (A->device != B->device) {
        fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): Tensor cihaz uyuşmazlığı: (%s) %s (%s) aynı cihazda olmalıdır!\n",
                line,
                A->device == DEVICE_CUDA ? "cuda" : "cpu",
                tensor_op_symbol(op),
                B->device == DEVICE_CUDA ? "cuda" : "cpu");
        return make_null();
    }

    if (A->device == DEVICE_CUDA) {
        if (!gpu_cuda_is_available() || A->cuda_data == NULL || B->cuda_data == NULL) {
            fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): CUDA tensor verisi geçersiz (cuda_data == NULL) veya GPU kullanılamıyor!\n",
                    line);
            return make_null();
        }
        ObjTensor* C = new_tensor(A->rows, A->cols, DEVICE_CUDA);
        if (C->device != DEVICE_CUDA || C->cuda_data == NULL) {
            fprintf(stderr, "CicekliScript Çalışma Zamanı Hatası (Satır %d): CUDA sonuç tensorü için GPU belleği ayrılamadı!\n",
                    line);
            return make_null();
        }
        if (op == TENSOR_OP_ADD) {
            gpu_cuda_add(A->cuda_data, B->cuda_data, C->cuda_data, A->total_elements);
        } else if (op == TENSOR_OP_SUB) {
            gpu_cuda_sub(A->cuda_data, B->cuda_data, C->cuda_data, A->total_elements);
        } else {
            gpu_cuda_mul(A->cuda_data, B->cuda_data, C->cuda_data, A->total_elements);
        }
        return make_obj((Obj*)C);
    }

    ObjTensor* C = new_tensor(A->rows, A->cols, DEVICE_CPU);
    for (int i = 0; i < A->total_elements; i++) {
        float a = A->data[i];
        float b = B->data[i];
        if (op == TENSOR_OP_ADD) C->data[i] = a + b;
        else if (op == TENSOR_OP_SUB) C->data[i] = a - b;
        else C->data[i] = a * b;
    }
    return make_obj((Obj*)C);
}

static Value method_tensor_add(Value self, size_t argc, Value* args, int line) {
    return tensor_binary_op(self, argc, args, line, TENSOR_OP_ADD);
}

static Value method_tensor_sub(Value self, size_t argc, Value* args, int line) {
    return tensor_binary_op(self, argc, args, line, TENSOR_OP_SUB);
}

static Value method_tensor_mul(Value self, size_t argc, Value* args, int line) {
    return tensor_binary_op(self, argc, args, line, TENSOR_OP_MUL);
}

static Value method_tensor_relu(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_null();
    ObjTensor* A = (ObjTensor*)self.as.obj;
    ObjTensor* C = new_tensor(A->rows, A->cols, A->device);

    if (A->device == DEVICE_CUDA && gpu_cuda_is_available() && A->cuda_data && C->device == DEVICE_CUDA && C->cuda_data) {
        gpu_cuda_relu(A->cuda_data, C->cuda_data, A->total_elements);
    } else {
        tensor_sync_to_host(A);
        for (int i = 0; i < A->total_elements; i++) {
            float v = A->data[i];
            C->data[i] = (v > 0.0f) ? v : 0.0f;
        }
    }
    return make_obj((Obj*)C);
}

static Value method_tensor_sigmoid(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_null();
    ObjTensor* A = (ObjTensor*)self.as.obj;
    ObjTensor* C = new_tensor(A->rows, A->cols, A->device);

    if (A->device == DEVICE_CUDA && gpu_cuda_is_available() && A->cuda_data && C->device == DEVICE_CUDA && C->cuda_data) {
        gpu_cuda_sigmoid(A->cuda_data, C->cuda_data, A->total_elements);
    } else {
        tensor_sync_to_host(A);
        for (int i = 0; i < A->total_elements; i++) {
            C->data[i] = 1.0f / (1.0f + expf(-A->data[i]));
        }
    }
    return make_obj((Obj*)C);
}

static Value method_tensor_sum(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_number(0.0);
    ObjTensor* A = (ObjTensor*)self.as.obj;

    if (A->device == DEVICE_CUDA && gpu_cuda_is_available() && A->cuda_data) {
        return make_number((double)gpu_cuda_sum(A->cuda_data, A->total_elements));
    } else {
        tensor_sync_to_host(A);
        double total = 0.0;
        for (int i = 0; i < A->total_elements; i++) total += A->data[i];
        return make_number(total);
    }
}

static Value method_tensor_mean(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_number(0.0);
    ObjTensor* A = (ObjTensor*)self.as.obj;
    if (A->total_elements <= 0) return make_number(0.0);
    Value s = method_tensor_sum(self, 0, NULL, line);
    return make_number(as_number(s) / (double)A->total_elements);
}

static Value method_tensor_tolist(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_null();
    ObjTensor* A = (ObjTensor*)self.as.obj;
    tensor_sync_to_host(A);

    ObjList* outer = new_list();
    if (A->rows > 1) {
        for (int r = 0; r < A->rows; r++) {
            ObjList* inner = new_list();
            for (int c = 0; c < A->cols; c++) {
                list_append(inner, make_number((double)A->data[r * A->cols + c]));
            }
            list_append(outer, make_obj((Obj*)inner));
        }
    } else {
        for (int c = 0; c < A->cols; c++) {
            list_append(outer, make_number((double)A->data[c]));
        }
    }
    return make_obj((Obj*)outer);
}

static Value method_tensor_print(Value self, size_t argc, Value* args, int line) {
    (void)argc; (void)args; (void)line;
    if (!is_tensor(self)) return make_null();
    char* str = tensor_to_string((ObjTensor*)self.as.obj);
    puts(str);
    free(str);
    return make_null();
}

// Method dispatcher for tensor.method(...)
Value tensor_get_method(Value tensor_val, const char* name) {
    if (!is_tensor(tensor_val)) return make_null();

    #define BIND_M(method_name, fn, arity) \
        if (strcmp(name, method_name) == 0) \
            return make_obj((Obj*)new_bound_method(tensor_val, make_obj((Obj*)new_native(method_name, fn, arity))))

    BIND_M("to", method_tensor_to, 1);
    BIND_M("cuda", method_tensor_cuda, 0);
    BIND_M("cpu", method_tensor_cpu, 0);
    BIND_M("matmul", method_tensor_matmul, 1);
    BIND_M("mm", method_tensor_matmul, 1);
    BIND_M("dot", method_tensor_matmul, 1);
    BIND_M("add", method_tensor_add, 1);
    BIND_M("sub", method_tensor_sub, 1);
    BIND_M("mul", method_tensor_mul, 1);
    BIND_M("relu", method_tensor_relu, 0);
    BIND_M("sigmoid", method_tensor_sigmoid, 0);
    BIND_M("sum", method_tensor_sum, 0);
    BIND_M("mean", method_tensor_mean, 0);
    BIND_M("tolist", method_tensor_tolist, 0);
    BIND_M("print", method_tensor_print, 0);

    #undef BIND_M
    return make_null();
}

// Property dispatcher for tensor.property (tensor.shape, tensor.device, tensor.rows, tensor.cols)
Value tensor_get_property(Value tensor_val, const char* name) {
    if (!is_tensor(tensor_val)) return make_null();
    ObjTensor* t = (ObjTensor*)tensor_val.as.obj;

    if (strcmp(name, "shape") == 0) {
        ObjList* sh = new_list();
        list_append(sh, make_number((double)t->rows));
        list_append(sh, make_number((double)t->cols));
        return make_obj((Obj*)sh);
    }
    if (strcmp(name, "device") == 0) {
        return make_obj((Obj*)copy_string(t->device == DEVICE_CUDA ? "cuda:0" : "cpu"));
    }
    if (strcmp(name, "rows") == 0) return make_number((double)t->rows);
    if (strcmp(name, "cols") == 0) return make_number((double)t->cols);
    if (strcmp(name, "elements") == 0) return make_number((double)t->total_elements);

    return make_null();
}
