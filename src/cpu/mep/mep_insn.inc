// The MeP instruction table: MEP_INSN(name, first halfword, second halfword, body).
//
// The bit patterns and most bodies are ported from mepulator's src/insn.in
// (Copyright (c) 2018 Ilya Zhuravlev, MIT; see THIRD_PARTY_NOTICES.md). Where that
// file and the published MeP description disagree, the description is followed; each
// such entry says so, and docs/hardware/mep.md lists them.
//
// A pattern is 16 bits, most significant first; letters are operand fields. Bodies
// see the first halfword as `op` and the second as `ext`, and use the helpers
// defined in mep_decode.cpp (RN, RM, RL, RN3, R0, SP, TP, CR, PC, NEXT, SIMM16 ...).

// MEP_PLAIN: it changes nothing but general registers, $hi, $lo and $sar, and does not ask
// where it is. MEP_ON: it may reach memory, branch or fail, but no control register changes
// that MepCpu::run looks at between instructions. Runs are made of these (MepCpu::Run).
#ifndef MEP_PLAIN
#define MEP_PLAIN MEP_INSN
#define MEP_ON MEP_INSN
#endif

// ---- moves
MEP_PLAIN(mov_rm,      "0000_nnnn_mmmm_0000", "", RN = RM;)
MEP_PLAIN(mov_imm8,    "0101_nnnn_iiii_iiii", "", RN = sext(op & 0xFF, 8);)
MEP_PLAIN(mov_imm16,   "1100_nnnn_0000_0001", "iiii_iiii_iiii_iiii", RN = SIMM16;)
MEP_PLAIN(movu_imm16,  "1100_nnnn_0001_0001", "iiii_iiii_iiii_iiii", RN = ext;)
MEP_PLAIN(movh,        "1100_nnnn_0010_0001", "iiii_iiii_iiii_iiii", RN = ext << 16;)
MEP_PLAIN(movu_imm24,  "1101_0nnn_IIII_IIII", "iiii_iiii_iiii_iiii", RN3 = ext << 8 | (op & 0xFF);)

// ---- arithmetic and logic
MEP_PLAIN(add,         "0110_nnnn_iiii_ii00", "", RN += sext((op >> 2) & 0x3F, 6);)
MEP_PLAIN(add3_sp,     "0100_nnnn_0iii_ii00", "", RN = SP + (op & 0x7C);)
MEP_PLAIN(add3_rl,     "1001_nnnn_mmmm_llll", "", RL = RN + RM;)
MEP_PLAIN(add3_imm16,  "1100_nnnn_mmmm_0000", "iiii_iiii_iiii_iiii", RN = RM + SIMM16;)
MEP_PLAIN(sub,         "0000_nnnn_mmmm_0100", "", RN -= RM;)
MEP_PLAIN(neg,         "0000_nnnn_mmmm_0001", "", RN = 0u - RM;)
MEP_PLAIN(and_rm,       "0001_nnnn_mmmm_0001", "", RN &= RM;)
MEP_PLAIN(or_rm,       "0001_nnnn_mmmm_0000", "", RN |= RM;)
MEP_PLAIN(xor_rm,       "0001_nnnn_mmmm_0010", "", RN ^= RM;)
MEP_PLAIN(nor,         "0001_nnnn_mmmm_0011", "", RN = ~(RN | RM);)
MEP_PLAIN(and3,        "1100_nnnn_mmmm_0101", "iiii_iiii_iiii_iiii", RN = RM & ext;)
MEP_PLAIN(or3,         "1100_nnnn_mmmm_0100", "iiii_iiii_iiii_iiii", RN = RM | ext;)
MEP_PLAIN(xor3,        "1100_nnnn_mmmm_0110", "iiii_iiii_iiii_iiii", RN = RM ^ ext;)
MEP_PLAIN(slt3_r0,     "0000_nnnn_mmmm_0010", "", R0 = static_cast<std::int32_t>(RN) < static_cast<std::int32_t>(RM);)
MEP_PLAIN(sltu3_r0,    "0000_nnnn_mmmm_0011", "", R0 = RN < RM;)
MEP_PLAIN(slt3_imm5,   "0110_nnnn_iiii_i001", "", R0 = static_cast<std::int32_t>(RN) < static_cast<std::int32_t>(IMM5);)
MEP_PLAIN(sltu3_imm5,  "0110_nnnn_iiii_i101", "", R0 = RN < IMM5;)
MEP_PLAIN(slt3_imm16,  "1100_nnnn_mmmm_0010", "iiii_iiii_iiii_iiii",
         RN = static_cast<std::int32_t>(RM) < static_cast<std::int32_t>(SIMM16);)
MEP_PLAIN(sltu3_imm16, "1100_nnnn_mmmm_0011", "iiii_iiii_iiii_iiii", RN = RM < ext;)
MEP_PLAIN(sra_rm,      "0010_nnnn_mmmm_1101", "", RN = sra(RN, RM & 31);)
MEP_PLAIN(srl_rm,      "0010_nnnn_mmmm_1100", "", RN >>= RM & 31;)
MEP_PLAIN(sll_rm,      "0010_nnnn_mmmm_1110", "", RN <<= RM & 31;)
MEP_PLAIN(sra_imm5,    "0110_nnnn_iiii_i011", "", RN = sra(RN, IMM5);)
MEP_PLAIN(srl_imm5,    "0110_nnnn_iiii_i010", "", RN >>= IMM5;)
MEP_PLAIN(sll_imm5,    "0110_nnnn_iiii_i110", "", RN <<= IMM5;)
MEP_PLAIN(sll3,        "0110_nnnn_iiii_i111", "", R0 = RN << IMM5;)
MEP_PLAIN(extb,        "0001_nnnn_0000_1101", "", RN = sext(RN, 8);)
MEP_PLAIN(exth,        "0001_nnnn_0010_1101", "", RN = sext(RN, 16);)
MEP_PLAIN(extub,       "0001_nnnn_1000_1101", "", RN &= 0xFF;)
MEP_PLAIN(extuh,       "0001_nnnn_1010_1101", "", RN &= 0xFFFF;)
MEP_PLAIN(sl1ad3,      "0010_nnnn_mmmm_0110", "", R0 = (RN << 1) + RM;)
MEP_PLAIN(sl2ad3,      "0010_nnnn_mmmm_0111", "", R0 = (RN << 2) + RM;)
// Description: the signed overflow flag of the sum or difference (mepulator: carry, borrow).
MEP_PLAIN(advck3,      "0000_nnnn_mmmm_0111", "",
         const std::uint32_t sum = RN + RM;
         R0 = ((~(RN ^ RM) & (RN ^ sum)) >> 31) & 1;)
MEP_PLAIN(sbvck3,      "0000_nnnn_mmmm_0101", "",
         const std::uint32_t diff = RN - RM;
         R0 = (((RN ^ RM) & (RN ^ diff)) >> 31) & 1;)
// Description, little-endian: $sar = 32 - 8 * ((disp + rm) & 3); big-endian: 8 * ((disp + rm) & 3).
MEP_PLAIN(ssarb,       "0001_00ii_mmmm_1100", "",
         const std::uint32_t bits = ((RM + ((op >> 8) & 3)) & 3) * 8;
         CR(sar) = c.swapped_lanes ? bits : 32 - bits;)
// Description: the high word of (rn:rm) shifted left by $sar & 0x3f (mepulator: a right shift).
MEP_PLAIN(fsft,        "0010_nnnn_mmmm_1111", "",
         const std::uint64_t wide = (static_cast<std::uint64_t>(RN) << 32 | RM) << (CR(sar) & 0x3F);
         RN = static_cast<std::uint32_t>(wide >> 32);)

// ---- loads and stores
MEP_ON(sb,          "0000_nnnn_mmmm_1000", "", c.store(RM, 1, RN);)
MEP_ON(sh_rm,       "0000_nnnn_mmmm_1001", "", c.store(RM, 2, RN);)
MEP_ON(sw_rm,       "0000_nnnn_mmmm_1010", "", c.store(RM, 4, RN);)
MEP_ON(lbu_rm,      "0000_nnnn_mmmm_1011", "", RN = c.load(RM, 1);)
MEP_ON(lb_rm,       "0000_nnnn_mmmm_1100", "", RN = sext(c.load(RM, 1), 8);)
MEP_ON(lh_rm,       "0000_nnnn_mmmm_1101", "", RN = sext(c.load(RM, 2), 16);)
MEP_ON(lw_rm,       "0000_nnnn_mmmm_1110", "", RN = c.load(RM, 4);)
MEP_ON(lhu_rm,      "0000_nnnn_mmmm_1111", "", RN = c.load(RM, 2);)
MEP_ON(sb_disp16,   "1100_nnnn_mmmm_1000", "dddd_dddd_dddd_dddd", c.store(RM + SIMM16, 1, RN);)
MEP_ON(sh_disp16,   "1100_nnnn_mmmm_1001", "dddd_dddd_dddd_dddd", c.store(RM + SIMM16, 2, RN);)
MEP_ON(sw_disp16,   "1100_nnnn_mmmm_1010", "dddd_dddd_dddd_dddd", c.store(RM + SIMM16, 4, RN);)
MEP_ON(lbu_disp16,  "1100_nnnn_mmmm_1011", "dddd_dddd_dddd_dddd", RN = c.load(RM + SIMM16, 1);)
MEP_ON(lb_disp16,   "1100_nnnn_mmmm_1100", "dddd_dddd_dddd_dddd", RN = sext(c.load(RM + SIMM16, 1), 8);)
MEP_ON(lh_disp16,   "1100_nnnn_mmmm_1101", "dddd_dddd_dddd_dddd", RN = sext(c.load(RM + SIMM16, 2), 16);)
MEP_ON(lw_disp16,   "1100_nnnn_mmmm_1110", "dddd_dddd_dddd_dddd", RN = c.load(RM + SIMM16, 4);)
MEP_ON(lhu_disp16,  "1100_nnnn_mmmm_1111", "dddd_dddd_dddd_dddd", RN = c.load(RM + SIMM16, 2);)
MEP_ON(sw_sp,       "0100_nnnn_0ddd_dd10", "", c.store(SP + (op & 0x7C), 4, RN);)
MEP_ON(lw_sp,       "0100_nnnn_0ddd_dd11", "", RN = c.load(SP + (op & 0x7C), 4);)
MEP_ON(sw_tp,       "0100_0nnn_1ddd_dd10", "", c.store(TP + (op & 0x7C), 4, RN3);)
MEP_ON(lw_tp,       "0100_0nnn_1ddd_dd11", "", RN3 = c.load(TP + (op & 0x7C), 4);)
MEP_ON(lbu_disp7,   "0100_1nnn_1ddd_dddd", "", RN3 = c.load(TP + (op & 0x7F), 1);)
MEP_ON(sb_disp7,    "1000_0nnn_0ddd_dddd", "", c.store(TP + (op & 0x7F), 1, RN3);)
MEP_ON(sh_disp7,    "1000_0nnn_1ddd_ddd0", "", c.store(TP + (op & 0x7E), 2, RN3);)
MEP_ON(lb_disp7,    "1000_1nnn_0ddd_dddd", "", RN3 = sext(c.load(TP + (op & 0x7F), 1), 8);)
MEP_ON(lh_disp7,    "1000_1nnn_1ddd_ddd0", "", RN3 = sext(c.load(TP + (op & 0x7E), 2), 16);)
MEP_ON(lhu_disp7,   "1000_1nnn_1ddd_ddd1", "", RN3 = c.load(TP + (op & 0x7E), 2);)
MEP_ON(sw_abs24,    "1110_nnnn_DDDD_DD10", "dddd_dddd_dddd_dddd", c.store(ext << 8 | (op & 0xFC), 4, RN);)
MEP_ON(lw_abs24,    "1110_nnnn_DDDD_DD11", "dddd_dddd_dddd_dddd", RN = c.load(ext << 8 | (op & 0xFC), 4);)

// ---- branches. A displacement is relative to the instruction's own address.
MEP_INSN(bra,         "1011_dddd_dddd_ddd0", "", c.branch(PC + sext(op & 0xFFE, 12));)
MEP_ON(beqz,        "1010_nnnn_dddd_ddd0", "", if (RN == 0) c.branch(PC + sext(op & 0xFE, 8));)
MEP_ON(bnez,        "1010_nnnn_dddd_ddd1", "", if (RN != 0) c.branch(PC + sext(op & 0xFE, 8));)
MEP_ON(beqi,        "1110_nnnn_iiii_0000", "dddd_dddd_dddd_dddd", if (RN == IMM4) c.branch(PC + DISP17);)
MEP_ON(bnei,        "1110_nnnn_iiii_0100", "dddd_dddd_dddd_dddd", if (RN != IMM4) c.branch(PC + DISP17);)
MEP_ON(bgei,        "1110_nnnn_iiii_1000", "dddd_dddd_dddd_dddd",
         if (static_cast<std::int32_t>(RN) >= static_cast<std::int32_t>(IMM4)) c.branch(PC + DISP17);)
MEP_ON(blti,        "1110_nnnn_iiii_1100", "dddd_dddd_dddd_dddd",
         if (static_cast<std::int32_t>(RN) < static_cast<std::int32_t>(IMM4)) c.branch(PC + DISP17);)
MEP_ON(beq,         "1110_nnnn_mmmm_0001", "dddd_dddd_dddd_dddd", if (RN == RM) c.branch(PC + DISP17);)
MEP_ON(bne,         "1110_nnnn_mmmm_0101", "dddd_dddd_dddd_dddd", if (RN != RM) c.branch(PC + DISP17);)
MEP_INSN(bsr_disp12,  "1011_dddd_dddd_ddd1", "", CR(lp) = NEXT; c.branch(PC + sext(op & 0xFFE, 12));)
MEP_INSN(bsr_disp24,  "1101_1DDD_DDDD_1001", "dddd_dddd_dddd_dddd", CR(lp) = NEXT; c.branch(PC + sext(TARGET24, 24));)
MEP_INSN(jmp_rm,      "0001_0000_mmmm_1110", "", c.branch_or_change_mode(RM);)
MEP_INSN(jmp_target24,"1101_1TTT_TTTT_1000", "tttt_tttt_tttt_tttt", c.branch((PC & 0xF0000000) | TARGET24);)
MEP_INSN(jsr,         "0001_0000_mmmm_1111", "", const std::uint32_t target = RM; CR(lp) = NEXT; c.branch(target);)
MEP_INSN(ret,         "0111_0000_0000_0010", "", c.branch_or_change_mode(CR(lp));)

// ---- repeat. The block is $rpb up to the instruction after $rpe; see MepCpu::run.
MEP_INSN(repeat,      "1110_nnnn_0000_1001", "dddd_dddd_dddd_dddd",
         CR(rpb) = NEXT;
         CR(rpe) = (PC + DISP17) & (c.bundles() ? ~7u : ~1u);
         CR(rpc) = RN;)
// Bit 0 of $rpe marks an endless loop. The description calls $rpc undefined afterwards;
// the reference simulator leaves 1 there, and so does this.
MEP_INSN(erepeat,     "1110_0000_0001_1001", "dddd_dddd_dddd_dddd",
         CR(rpb) = NEXT;
         CR(rpe) = ((PC + DISP17) & (c.bundles() ? ~7u : ~1u)) | 1;
         CR(rpc) = 1;)

// ---- control
MEP_INSN(stc,         "0111_nnnn_iiii_100I", "", c.write_ctrl(CSRN, RN);)
MEP_ON(ldc,         "0111_nnnn_iiii_101I", "", RN = c.read_ctrl(CSRN);)
MEP_ON(dsp,         "1111_nnnn_mmmm_0000", "cccc_cccc_cccc_cccc",
         const auto code = static_cast<std::uint16_t>(ext);
         if (!c.media_core || (!c.bits.execute(code, RN, RM) && !c.bins.execute(code, RN, RM)))
             c.reserved_instruction(op, static_cast<int>(ext & 0xFFFF));)
MEP_INSN(stcb,        "1111_nnnn_0000_0100", "aaaa_aaaa_aaaa_aaaa", c.control_bus_write(ext, RN);)
MEP_INSN(ldcb,        "1111_nnnn_0001_0100", "aaaa_aaaa_aaaa_aaaa", RN = c.control_bus_read(ext);)
MEP_INSN(stcb_r,      "0111_nnnn_mmmm_1100", "", c.control_bus_write(RM, RN);)
MEP_INSN(ldcb_r,      "0111_nnnn_mmmm_1101", "", RN = c.control_bus_read(RM);)
MEP_INSN(di,          "0111_0000_0000_0000", "", CR(psw) &= ~meppsw::iec;)
MEP_INSN(ei,          "0111_0000_0001_0000", "", CR(psw) |= meppsw::iec;)
MEP_INSN(reti,        "0111_0000_0001_0010", "", c.return_from_exception();)
MEP_INSN(sleep,       "0111_0000_0110_0010", "", c.sleeping_ = true;)
MEP_INSN(halt,        "0111_0000_0010_0010", "", CR(psw) |= meppsw::halt; c.sleeping_ = true;)
MEP_INSN(break_insn,  "0111_0000_0011_0010", "", c.enter_exception(PC, 4, 0x10);)
// Description: swi only raises a request bit in $exc; it is taken at the next
// instruction boundary if $psw enables it (mepulator: taken at once).
MEP_INSN(swi,         "0111_0000_00ii_0110", "", CR(exc) |= 1u << (4 + ((op >> 4) & 3));)
MEP_PLAIN(syncm,       "0111_0000_0001_0001", "", )
// Prefetch hints: nothing to do without a cache.
MEP_PLAIN(pref,        "0111_iiii_mmmm_0101", "", )
MEP_PLAIN(prefd,       "1111_iiii_mmmm_0011", "dddd_dddd_dddd_dddd", )
// These belong to options (coprocessor, cache, debug unit) that the Cmep is modelled
// without; the description makes them reserved instructions then.
MEP_INSN(synccp,      "0111_0000_0010_0001", "", if (!c.media_core) c.reserved_instruction(op);)
MEP_INSN(cache,       "0111_iiii_mmmm_0100", "", if (!c.media_core) c.reserved_instruction(op);)
MEP_INSN(dret,        "0111_0000_0001_0011", "", c.reserved_instruction(op);)
MEP_INSN(dbreak,      "0111_0000_0011_0011", "", c.reserved_instruction(op);)
MEP_INSN(jsrv,        "0001_1000_mmmm_1111", "",
         if (c.media_core) c.call_in_other_mode(RM); else c.reserved_instruction(op);)
MEP_INSN(bsrv,        "1101_1DDD_DDDD_1011", "dddd_dddd_dddd_dddd",
         if (c.media_core) c.call_in_other_mode(PC + sext(TARGET24, 24)); else c.reserved_instruction(op, ext);)

// ---- the vector unit (Venezia's cores only, see ivc2.h): loads, stores and branches on
// its flags. Words and smaller take the low half of a register and are sign-extended on
// the way in, except the two marked u.
MEP_ON(swcpi,       "0011_nnnn_mmmm_0000", "", VECTOR(op, -1); store_vector(c, RM, 4, VN); RM += 4;)
MEP_ON(lwcpi,       "0011_nnnn_mmmm_0001", "", VECTOR(op, -1); VN = load_vector(c, RM, 4); RM += 4;)
MEP_ON(smcpi,       "0011_nnnn_mmmm_0010", "", VECTOR(op, -1); store_vector(c, RM, 8, VN); RM += 8;)
MEP_ON(lmcpi,       "0011_nnnn_mmmm_0011", "", VECTOR(op, -1); VN = load_vector(c, RM, 8); RM += 8;)
MEP_ON(swcp,        "0011_nnnn_mmmm_1000", "", VECTOR(op, -1); store_vector(c, RM, 4, VN);)
MEP_ON(lwcp,        "0011_nnnn_mmmm_1001", "", VECTOR(op, -1); VN = load_vector(c, RM, 4);)
MEP_ON(smcp,        "0011_nnnn_mmmm_1010", "", VECTOR(op, -1); store_vector(c, RM, 8, VN);)
MEP_ON(lmcp,        "0011_nnnn_mmmm_1011", "", VECTOR(op, -1); VN = load_vector(c, RM, 8);)
MEP_ON(swcp_disp16, "1111_nnnn_mmmm_1100", "dddd_dddd_dddd_dddd", VECTOR(op, ext); store_vector(c, RM + SIMM16, 4, VN);)
MEP_ON(lwcp_disp16, "1111_nnnn_mmmm_1101", "dddd_dddd_dddd_dddd", VECTOR(op, ext); VN = load_vector(c, RM + SIMM16, 4);)
MEP_ON(smcp_disp16, "1111_nnnn_mmmm_1110", "dddd_dddd_dddd_dddd", VECTOR(op, ext); store_vector(c, RM + SIMM16, 8, VN);)
MEP_ON(lmcp_disp16, "1111_nnnn_mmmm_1111", "dddd_dddd_dddd_dddd", VECTOR(op, ext); VN = load_vector(c, RM + SIMM16, 8);)
// The address is stepped afterwards. MM 00 adds the displacement; 10 and 11 go round in the ring
// of $mb0 and $me0 or of $mb1 and $me1 (step_address).
MEP_ON(sbcpa,       "1111_nnnn_mmmm_0101", "0000_MMdd_dddd_dddd", STEPPED(op, ext, store_vector(c, RM, 1, VN));)
MEP_ON(shcpa,       "1111_nnnn_mmmm_0101", "0001_MMdd_dddd_dddd", STEPPED(op, ext, store_vector(c, RM, 2, VN));)
MEP_ON(swcpa,       "1111_nnnn_mmmm_0101", "0010_MMdd_dddd_dddd", STEPPED(op, ext, store_vector(c, RM, 4, VN));)
MEP_ON(smcpa,       "1111_nnnn_mmmm_0101", "0011_MMdd_dddd_dddd", STEPPED(op, ext, store_vector(c, RM, 8, VN));)
MEP_ON(lbcpa,       "1111_nnnn_mmmm_0101", "0100_MMdd_dddd_dddd", STEPPED(op, ext, VN = load_vector(c, RM, 1));)
MEP_ON(lhcpa,       "1111_nnnn_mmmm_0101", "0101_MMdd_dddd_dddd", STEPPED(op, ext, VN = load_vector(c, RM, 2));)
MEP_ON(lwcpa,       "1111_nnnn_mmmm_0101", "0110_MMdd_dddd_dddd", STEPPED(op, ext, VN = load_vector(c, RM, 4));)
MEP_ON(lmcpa,       "1111_nnnn_mmmm_0101", "0111_MMdd_dddd_dddd", STEPPED(op, ext, VN = load_vector(c, RM, 8));)
MEP_ON(lbucpa,      "1111_nnnn_mmmm_0101", "1100_00dd_dddd_dddd", VECTOR(op, ext); VN = c.load(RM, 1); RM += DISP10;)
MEP_ON(lhucpa,      "1111_nnnn_mmmm_0101", "1101_00dd_dddd_dddd", VECTOR(op, ext); VN = c.load(RM & ~1u, 2); RM += DISP10;)
MEP_ON(sbcp,        "1111_nnnn_mmmm_0110", "0000_dddd_dddd_dddd", VECTOR(op, ext); store_vector(c, RM + DISP12, 1, VN);)
MEP_ON(shcp,        "1111_nnnn_mmmm_0110", "0001_dddd_dddd_dddd", VECTOR(op, ext); store_vector(c, RM + DISP12, 2, VN);)
MEP_ON(lbcp,        "1111_nnnn_mmmm_0110", "0100_dddd_dddd_dddd", VECTOR(op, ext); VN = load_vector(c, RM + DISP12, 1);)
MEP_ON(lhcp,        "1111_nnnn_mmmm_0110", "0101_dddd_dddd_dddd", VECTOR(op, ext); VN = load_vector(c, RM + DISP12, 2);)
MEP_ON(lbucp,       "1111_nnnn_mmmm_0110", "1100_dddd_dddd_dddd", VECTOR(op, ext); VN = c.load(RM + DISP12, 1);)
MEP_ON(lhucp,       "1111_nnnn_mmmm_0110", "1101_dddd_dddd_dddd", VECTOR(op, ext); VN = c.load((RM + DISP12) & ~1u, 2);)
MEP_ON(bcpeq,       "1101_1000_0000_0100", "dddd_dddd_dddd_dddd", VECTOR(op, ext); if (!(VFLAGS & 1)) c.branch(PC + DISP17);)
MEP_ON(bcpne,       "1101_1000_0000_0101", "dddd_dddd_dddd_dddd", VECTOR(op, ext); if (VFLAGS & 1) c.branch(PC + DISP17);)
MEP_ON(vector_op,   "1111_xxxx_xxxx_0111", "xxxx_xxxx_xxxx_xxxx", c.vector_instruction(op, ext);)

// ---- bit manipulation
MEP_ON(bsetm,       "0010_0iii_mmmm_0000", "", c.store(RM, 1, c.load(RM, 1) | BIT3);)
MEP_ON(bclrm,       "0010_0iii_mmmm_0001", "", c.store(RM, 1, c.load(RM, 1) & ~BIT3);)
MEP_ON(bnotm,       "0010_0iii_mmmm_0010", "", c.store(RM, 1, c.load(RM, 1) ^ BIT3);)
MEP_ON(btstm,       "0010_0iii_mmmm_0011", "", R0 = c.load(RM, 1) & BIT3;)
MEP_ON(tas,         "0010_nnnn_mmmm_0100", "",
         const std::uint32_t addr = RM;
         const std::uint32_t old = c.load(addr, 1);
         c.store(addr, 1, 1);
         RN = old;)

// ---- multiply and divide
MEP_PLAIN(mul,         "0001_nnnn_mmmm_0100", "", set_hi_lo(c, smul(RN, RM));)
MEP_PLAIN(mulu,        "0001_nnnn_mmmm_0101", "", set_hi_lo(c, umul(RN, RM));)
MEP_PLAIN(mulr,        "0001_nnnn_mmmm_0110", "", set_hi_lo(c, smul(RN, RM)); RN = CR(lo);)
MEP_PLAIN(mulru,       "0001_nnnn_mmmm_0111", "", set_hi_lo(c, umul(RN, RM)); RN = CR(lo);)
MEP_PLAIN(madd,        "1111_nnnn_mmmm_0001", "0011_0000_0000_0100", set_hi_lo(c, hi_lo(c) + smul(RN, RM));)
MEP_PLAIN(maddu,       "1111_nnnn_mmmm_0001", "0011_0000_0000_0101", set_hi_lo(c, hi_lo(c) + umul(RN, RM));)
MEP_PLAIN(maddr,       "1111_nnnn_mmmm_0001", "0011_0000_0000_0110", set_hi_lo(c, hi_lo(c) + smul(RN, RM)); RN = CR(lo);)
MEP_PLAIN(maddru,      "1111_nnnn_mmmm_0001", "0011_0000_0000_0111", set_hi_lo(c, hi_lo(c) + umul(RN, RM)); RN = CR(lo);)
// Description: a zero divisor raises the zero-divide exception (mepulator: clears $hi and $lo).
MEP_ON(div,         "0001_nnnn_mmmm_1000", "",
         const std::int32_t lhs = static_cast<std::int32_t>(RN);
         const std::int32_t rhs = static_cast<std::int32_t>(RM);
         if (rhs == 0) {
             c.zero_divide();
         } else if (lhs == INT32_MIN && rhs == -1) {
             CR(lo) = 0x80000000u;
             CR(hi) = 0;
         } else {
             CR(lo) = static_cast<std::uint32_t>(lhs / rhs);
             CR(hi) = static_cast<std::uint32_t>(lhs % rhs);
         })
MEP_ON(divu,        "0001_nnnn_mmmm_1001", "",
         if (RM == 0) {
             c.zero_divide();
         } else {
             const std::uint32_t lhs = RN;
             const std::uint32_t rhs = RM;
             CR(lo) = lhs / rhs;
             CR(hi) = lhs % rhs;
         })

// ---- the 0xF..1 group, told apart by the second halfword
MEP_PLAIN(ldz,         "1111_nnnn_mmmm_0001", "0000_0000_0000_0000", RN = clz32(RM);)
// Description: both wrap at 32 bits (mepulator widens to 64).
MEP_PLAIN(ave,         "1111_nnnn_mmmm_0001", "0000_0000_0000_0010", RN = sra(RN + RM + 1, 1);)
MEP_PLAIN(abs,         "1111_nnnn_mmmm_0001", "0000_0000_0000_0011",
         const std::uint32_t diff = RN - RM;
         RN = (diff >> 31) ? 0u - diff : diff;)
MEP_PLAIN(min,         "1111_nnnn_mmmm_0001", "0000_0000_0000_0100",
         if (static_cast<std::int32_t>(RM) < static_cast<std::int32_t>(RN)) RN = RM;)
MEP_PLAIN(max,         "1111_nnnn_mmmm_0001", "0000_0000_0000_0101",
         if (static_cast<std::int32_t>(RM) > static_cast<std::int32_t>(RN)) RN = RM;)
MEP_PLAIN(minu,        "1111_nnnn_mmmm_0001", "0000_0000_0000_0110", if (RM < RN) RN = RM;)
MEP_PLAIN(maxu,        "1111_nnnn_mmmm_0001", "0000_0000_0000_0111", if (RM > RN) RN = RM;)
MEP_PLAIN(sadd,        "1111_nnnn_mmmm_0001", "0000_0000_0000_1000",
         RN = saturate(static_cast<std::int64_t>(static_cast<std::int32_t>(RN)) + static_cast<std::int32_t>(RM));)
MEP_PLAIN(saddu,       "1111_nnnn_mmmm_0001", "0000_0000_0000_1001",
         const std::uint64_t sum = static_cast<std::uint64_t>(RN) + RM;
         RN = sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sum);)
MEP_PLAIN(ssub,        "1111_nnnn_mmmm_0001", "0000_0000_0000_1010",
         RN = saturate(static_cast<std::int64_t>(static_cast<std::int32_t>(RN)) - static_cast<std::int32_t>(RM));)
MEP_PLAIN(ssubu,       "1111_nnnn_mmmm_0001", "0000_0000_0000_1011", RN = RN > RM ? RN - RM : 0u;)
MEP_PLAIN(clip,        "1111_nnnn_0000_0001", "0001_0000_iiii_i000",
         const std::uint32_t bits = (ext >> 3) & 31;
         const std::int32_t value = static_cast<std::int32_t>(RN);
         if (bits == 0) {
             RN = 0;
         } else {
             const std::int32_t high = static_cast<std::int32_t>((1u << (bits - 1)) - 1);
             const std::int32_t low = -high - 1;
             RN = static_cast<std::uint32_t>(value > high ? high : value < low ? low : value);
         })
MEP_PLAIN(clipu,       "1111_nnnn_0000_0001", "0001_0000_iiii_i001",
         const std::uint32_t bits = (ext >> 3) & 31;
         const std::int32_t value = static_cast<std::int32_t>(RN);
         const std::uint32_t high = (1u << bits) - 1;
         if (bits == 0 || value < 0)
             RN = 0;
         else if (static_cast<std::uint32_t>(value) > high)
             RN = high;)
// Description (the C5 additions, from the reference simulator): the old value of rl
// is compared with memory, zero-extended; rl takes the memory value; equal stores rn
// (mepulator compares with rn, stores rl and sign-extends).
MEP_ON(casb3,       "1111_nnnn_mmmm_0001", "0010_llll_0000_0000", compare_and_swap(c, RM, 1, EXT_RL, RN);)
MEP_ON(cash3,       "1111_nnnn_mmmm_0001", "0010_llll_0000_0001", compare_and_swap(c, RM, 2, EXT_RL, RN);)
MEP_ON(casw3,       "1111_nnnn_mmmm_0001", "0010_llll_0000_0010", compare_and_swap(c, RM, 4, EXT_RL, RN);)

#undef MEP_PLAIN
#undef MEP_ON
