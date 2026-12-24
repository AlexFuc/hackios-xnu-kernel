#!/usr/bin/env python3
# Adapted from iola1999/hackios-xnu-userland a8aad6da9c08d0066ecdf65d6de26584b6804463.
"""Host ASan+UBSan unit test for AIR sampler PHI resolution.

Extracts choosable_sampler(), sampler_slot(), and resolve_sampler_phi() directly
from tools/mesa/air/air_to_nir.c and tools/mesa/air/air_ptr_phi.inc, and checks:
  1. Distinct sampler bindings in a PHI lower to an AIR_VAL_PTR with binding 0 and
     a register-backed dynamic offset (used as nir_tex_src_sampler_offset).
  2. Identical sampler bindings fold directly without allocating a PHI register.
  3. Loop-carried (unresolved back-edge) sampler PHIs allocate a PHI register.
  4. Non-sampler pointers (e.g. UBO/texture) are rejected by resolve_sampler_phi().
  5. air_ptr_phi.inc wires resolve_sampler_phi() into resolve_pointer_phi() and
     air_cfg.inc writes sampler_slot() on PHI edges.
"""
from __future__ import annotations

import pathlib
import os
import re
import subprocess
import tempfile

AIR_DIR = pathlib.Path(os.environ["ANNIBALE_AIR_DIR"])
AIR_TO_NIR = AIR_DIR / "air_to_nir.c"
AIR_PTR_PHI = AIR_DIR / "air_ptr_phi.inc"
AIR_CFG = AIR_DIR / "air_cfg.inc"


def cut_func(src: str, ret_type: str, name: str) -> str:
    m = re.search(rf"static {re.escape(ret_type)}\n{name}\([^)]*\)\n\{{", src)
    assert m, f"function {name} not found"
    i = m.end() - 1
    depth = 0
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start() : i + 1]
        i += 1
    raise AssertionError(f"unterminated {name}")


HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum air_ptr_class {
   AIR_PTR_NONE = 0,
   AIR_PTR_UBO,
   AIR_PTR_TEXTURE,
   AIR_PTR_SAMPLER,
};

typedef struct nir_def {
   const char *op;
   uint64_t imm;
   const struct nir_def *src;
} nir_def;

typedef struct {
   unsigned count;
   nir_def nodes[64];
   void *impl;
} nir_builder;

struct air_ptr {
   enum air_ptr_class class;
   unsigned binding;
   bool is_null;
   nir_def *offset;
};

enum air_val_kind {
   AIR_VAL_NONE = 0,
   AIR_VAL_PTR,
};

struct air_val {
   enum air_val_kind kind;
   struct air_ptr ptr;
};

struct air_value {
   int id;
};

struct air_block {
   unsigned index;
};

struct air_inst {
   struct air_value base;
   unsigned num_operands;
   const struct air_value *operands[4];
   const struct air_block *targets[4];
};

struct hash_entry {
   const void *key;
   void *data;
};

struct hash_table {
   unsigned count;
   struct hash_entry entries[32];
};

struct air_ctx {
   nir_builder b;
   struct hash_table *values;
   struct hash_table *phi_regs;
   struct air_val pool[32];
   unsigned pool_used;
};

static struct hash_entry *
_mesa_hash_table_search(struct hash_table *t, const void *key)
{
   for (unsigned i = 0; i < t->count; i++)
      if (t->entries[i].key == key)
         return &t->entries[i];
   return NULL;
}

static void
_mesa_hash_table_insert(struct hash_table *t, const void *key, void *data)
{
   for (unsigned i = 0; i < t->count; i++) {
      if (t->entries[i].key == key) {
         t->entries[i].data = data;
         return;
      }
   }
   assert(t->count < 32);
   t->entries[t->count++] = (struct hash_entry){ .key = key, .data = data };
}

static nir_def *
emit(nir_builder *b, const char *op, uint64_t imm, const nir_def *src)
{
   assert(b->count < 64);
   nir_def *d = &b->nodes[b->count++];
   d->op = op;
   d->imm = imm;
   d->src = src;
   return d;
}

static nir_builder *entry_builder_ptr;
static nir_builder nir_builder_at(int cursor) { (void)cursor; return *entry_builder_ptr; }
static int nir_before_impl(void *impl) { (void)impl; return 0; }
static nir_def *nir_decl_reg(nir_builder *b, unsigned comps, unsigned bits, unsigned num) {
   (void)b;
   assert(comps == 1 && bits == 32 && num == 0);
   return emit(entry_builder_ptr, "decl_reg", 0, NULL);
}
static nir_def *nir_load_reg(nir_builder *b, nir_def *reg) { return emit(b, "load_reg", 0, reg); }
static nir_def *nir_imm_int(nir_builder *b, uint32_t imm) { return emit(b, "imm", imm, NULL); }
static nir_def *nir_iadd_imm(nir_builder *b, nir_def *x, uint32_t imm) { return emit(b, "iadd_imm", imm, x); }

static bool
same_ptr(const struct air_ptr *a, const struct air_ptr *b)
{
   return a->class == b->class && a->binding == b->binding &&
          a->is_null == b->is_null && a->offset == b->offset;
}

static struct air_val *
air_val_ptr(struct air_ctx *c, struct air_ptr p)
{
   assert(c->pool_used < 32);
   struct air_val *v = &c->pool[c->pool_used++];
   v->kind = AIR_VAL_PTR;
   v->ptr = p;
   return v;
}

static void
air_set(struct air_ctx *c, const struct air_value *k, struct air_val *v)
{
   _mesa_hash_table_insert(c->values, k, v);
}

__FUNCS__

int
main(void)
{
   nir_builder entry = { 0 };
   entry_builder_ptr = &entry;
   struct hash_table values = { 0 }, phi_regs = { 0 };
   struct air_ctx c = { .values = &values, .phi_regs = &phi_regs };
   bool reachable[4] = { true, true, true, false };
   struct air_block b0 = { 0 }, b1 = { 1 }, b2 = { 2 }, b3 = { 3 };

   struct air_value v_s0 = { 1 }, v_s1 = { 2 }, v_tex = { 3 }, v_back = { 4 };
   struct air_val s0 = { .kind = AIR_VAL_PTR, .ptr = { .class = AIR_PTR_SAMPLER, .binding = 0 } };
   struct air_val s1 = { .kind = AIR_VAL_PTR, .ptr = { .class = AIR_PTR_SAMPLER, .binding = 1 } };
   struct air_val t0 = { .kind = AIR_VAL_PTR, .ptr = { .class = AIR_PTR_TEXTURE, .binding = 0 } };
   air_set(&c, &v_s0, &s0);
   air_set(&c, &v_s1, &s1);
   air_set(&c, &v_tex, &t0);

   /* 1. Distinct samplers (0 vs 1) -> dynamic binding 0 + register load offset */
   struct air_inst phi_diff = {
      .base = { 10 },
      .num_operands = 2,
      .operands = { &v_s0, &v_s1 },
      .targets = { &b0, &b1 },
   };
   assert(resolve_sampler_phi(&c, &phi_diff, reachable));
   struct hash_entry *re = _mesa_hash_table_search(&phi_regs, &phi_diff);
   struct hash_entry *ve = _mesa_hash_table_search(&values, &phi_diff.base);
   assert(re != NULL && ve != NULL);
   struct air_val *out = ve->data;
   assert(out->kind == AIR_VAL_PTR);
   assert(out->ptr.class == AIR_PTR_SAMPLER);
   assert(out->ptr.binding == 0);
   assert(out->ptr.offset != NULL && out->ptr.offset->src == re->data);

   /* Verify sampler_slot on both static and already-dynamic samplers */
   nir_def *slot0 = sampler_slot(&c, &s0.ptr);
   nir_def *slot1 = sampler_slot(&c, &s1.ptr);
   nir_def *slot_dyn = sampler_slot(&c, &out->ptr);
   assert(slot0->imm == 0 && slot1->imm == 1);
   assert(slot_dyn->src == out->ptr.offset && slot_dyn->imm == 0);

   /* 2. Identical samplers -> folded directly, no phi_reg allocated */
   struct air_inst phi_same = {
      .base = { 11 },
      .num_operands = 2,
      .operands = { &v_s1, &v_s1 },
      .targets = { &b0, &b1 },
   };
   assert(resolve_sampler_phi(&c, &phi_same, reachable));
   assert(_mesa_hash_table_search(&phi_regs, &phi_same) == NULL);
   struct air_val *same_out = _mesa_hash_table_search(&values, &phi_same.base)->data;
   assert(same_out == &s1);

   /* 3. Loop-carried sampler PHI -> allocates phi_reg */
   struct air_inst phi_loop = {
      .base = { 12 },
      .num_operands = 2,
      .operands = { &v_s0, &v_back },
      .targets = { &b0, &b2 },
   };
   assert(resolve_sampler_phi(&c, &phi_loop, reachable));
   assert(_mesa_hash_table_search(&phi_regs, &phi_loop) != NULL);

   /* 4. Non-sampler operand -> returns false */
   struct air_inst phi_tex = {
      .base = { 13 },
      .num_operands = 2,
      .operands = { &v_tex, &v_s0 },
      .targets = { &b0, &b1 },
   };
   assert(!resolve_sampler_phi(&c, &phi_tex, reachable));

   /* Unreachable non-sampler edge is ignored */
   struct air_inst phi_unreach = {
      .base = { 14 },
      .num_operands = 2,
      .operands = { &v_s0, &v_tex },
      .targets = { &b0, &b3 },
   };
   assert(resolve_sampler_phi(&c, &phi_unreach, reachable));
   assert(_mesa_hash_table_search(&values, &phi_unreach.base)->data == &s0);

   puts("test-air-sampler-phi: PASS");
   return 0;
}
"""


def main() -> None:
    to_nir_src = AIR_TO_NIR.read_text()
    ptr_phi_src = AIR_PTR_PHI.read_text()
    cfg_src = AIR_CFG.read_text()

    assert "resolve_sampler_phi(c, in, reachable)" in ptr_phi_src
    assert "sampler_slot(c, &from->ptr)" in cfg_src

    funcs = "\n\n".join([
        cut_func(to_nir_src, "bool", "choosable_sampler"),
        cut_func(to_nir_src, "nir_def *", "sampler_slot"),
        cut_func(ptr_phi_src, "bool", "resolve_sampler_phi"),
    ])

    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "test.c"
        exe = pathlib.Path(td) / "test"
        src.write_text(HARNESS.replace("__FUNCS__", funcs))
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", str(src), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
