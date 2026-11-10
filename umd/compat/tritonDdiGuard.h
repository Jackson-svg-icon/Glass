/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>

/* Registry state is separately owned; no delayed pointer into pDrvPrivate. */
typedef struct TritonDdiScope {
    void *control;
    bool construction;
    bool committed;
    bool progress;
    void (*abort_create)(const void *);
} TritonDdiScope;

bool tritonDdiCreate(const void *owner, TritonDdiScope *scope,
                     void (*abort_create)(const void *),
                     void (*process_runtime)(const void *));
bool tritonDdiEnter(const void *owner, TritonDdiScope *scope);
void tritonDdiLeave(TritonDdiScope *scope);
void *tritonDdiCloseBegin(const void *owner);
void tritonDdiCloseEnd(void *control);
void tritonDdiDispose(void **control);

/* All current Triton builds use the pinned Clang toolchain. Cleanup covers
 * every ordinary return, including the numerous error paths in DDI bodies. */
#if !defined(__clang__) && !defined(__GNUC__)
#error Triton DDI scopes require compiler cleanup attribute support
#endif
#define TRITON_DDI_GUARD(owner_, failure_) \
    TritonDdiScope _triton_ddi_scope __attribute__((cleanup(tritonDdiLeave))) = {0}; \
    if (!tritonDdiEnter((owner_), &_triton_ddi_scope)) { failure_; }
#define TRITON_DDI_CREATE_SCOPE(owner_, abort_, process_, failure_) \
    TritonDdiScope _triton_ddi_scope __attribute__((cleanup(tritonDdiLeave))) = {0}; \
    if (!tritonDdiCreate((owner_), &_triton_ddi_scope, (abort_), (process_))) { failure_; }
#define TRITON_DDI_CREATE_COMMIT() (_triton_ddi_scope.committed = true)

#define TRITON_DDI_PROGRESS() (_triton_ddi_scope.progress = true)
#define TRITON_DDI_DESTROY_SCOPE(owner_, failure_) \
    void *_triton_close_scope __attribute__((cleanup(tritonDdiDispose))) = tritonDdiCloseBegin(owner_); \
    if (!_triton_close_scope) { failure_; }
