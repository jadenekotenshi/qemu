/*
 * Motorola 88000 helper definitions
 *
 * Copyright (c) 2026 LEMU contributors
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

DEF_HELPER_FLAGS_2(raise, TCG_CALL_NO_WG, noreturn, env, i32)
DEF_HELPER_FLAGS_2(raise_fp, TCG_CALL_NO_WG, noreturn, env, i32)
DEF_HELPER_FLAGS_3(divu, TCG_CALL_NO_WG, i32, env, i32, i32)
DEF_HELPER_FLAGS_3(div, TCG_CALL_NO_WG, i32, env, i32, i32)

DEF_HELPER_FLAGS_2(ldcr, TCG_CALL_NO_WG, i32, env, i32)
DEF_HELPER_3(stcr, void, env, i32, i32)
DEF_HELPER_FLAGS_2(fldcr, TCG_CALL_NO_WG, i32, env, i32)
DEF_HELPER_FLAGS_3(fstcr, TCG_CALL_NO_WG, void, env, i32, i32)
DEF_HELPER_1(rte, void, env)
DEF_HELPER_FLAGS_3(idle, TCG_CALL_NO_WG, void, env, i32, i32)

DEF_HELPER_FLAGS_3(fadd_s, TCG_CALL_NO_WG, i32, env, i32, i32)
DEF_HELPER_FLAGS_3(fsub_s, TCG_CALL_NO_WG, i32, env, i32, i32)
DEF_HELPER_FLAGS_3(fmul_s, TCG_CALL_NO_WG, i32, env, i32, i32)
DEF_HELPER_FLAGS_3(fdiv_s, TCG_CALL_NO_WG, i32, env, i32, i32)
DEF_HELPER_FLAGS_3(fadd_d, TCG_CALL_NO_WG, i64, env, i64, i64)
DEF_HELPER_FLAGS_3(fsub_d, TCG_CALL_NO_WG, i64, env, i64, i64)
DEF_HELPER_FLAGS_3(fmul_d, TCG_CALL_NO_WG, i64, env, i64, i64)
DEF_HELPER_FLAGS_3(fdiv_d, TCG_CALL_NO_WG, i64, env, i64, i64)
/* Double precision operands, rounded to single precision */
DEF_HELPER_FLAGS_3(fadd_ds, TCG_CALL_NO_WG, i32, env, i64, i64)
DEF_HELPER_FLAGS_3(fsub_ds, TCG_CALL_NO_WG, i32, env, i64, i64)
DEF_HELPER_FLAGS_3(fmul_ds, TCG_CALL_NO_WG, i32, env, i64, i64)
DEF_HELPER_FLAGS_3(fdiv_ds, TCG_CALL_NO_WG, i32, env, i64, i64)
DEF_HELPER_FLAGS_2(fext, TCG_CALL_NO_WG, i64, env, i32)
DEF_HELPER_FLAGS_3(fcmp, TCG_CALL_NO_WG, i32, env, i64, i64)
DEF_HELPER_FLAGS_2(flt_s, TCG_CALL_NO_WG, i32, env, i32)
DEF_HELPER_FLAGS_2(flt_d, TCG_CALL_NO_WG, i64, env, i32)
DEF_HELPER_FLAGS_2(fint, TCG_CALL_NO_WG, i32, env, i64)
DEF_HELPER_FLAGS_2(fnint, TCG_CALL_NO_WG, i32, env, i64)
DEF_HELPER_FLAGS_2(ftrnc, TCG_CALL_NO_WG, i32, env, i64)
