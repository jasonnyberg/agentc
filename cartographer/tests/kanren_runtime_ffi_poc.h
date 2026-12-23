#ifndef KANREN_RUNTIME_FFI_POC_H
#define KANREN_RUNTIME_FFI_POC_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct agentc_logic_runtime_ctx agentc_logic_runtime_ctx;
typedef unsigned int ltv;

agentc_logic_runtime_ctx* agentc_logic_runtime_create(void);
void agentc_logic_runtime_destroy(agentc_logic_runtime_ctx* ctx);

unsigned long long agentc_logic_runtime_value_from_ltv(agentc_logic_runtime_ctx* ctx, ltv value);
ltv agentc_logic_runtime_value_to_ltv(agentc_logic_runtime_ctx* ctx, unsigned long long value);

void agentc_logic_runtime_value_retain(agentc_logic_runtime_ctx* ctx, unsigned long long value);
void agentc_logic_runtime_value_release(agentc_logic_runtime_ctx* ctx, unsigned long long value);

unsigned long long agentc_logic_runtime_copy_last_error(agentc_logic_runtime_ctx* ctx);
unsigned long long agentc_logic_eval(agentc_logic_runtime_ctx* ctx, unsigned long long spec);
ltv agentc_logic_eval_ltv(ltv spec);

#ifdef __cplusplus
}
#endif

#endif
