// Copyright (c) 2026 solidjoker
// SPDX-License-Identifier: MIT

package com.notifyme.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * [S2EvalRunner.localFailureReason]（端侧未交付原因归并）的专属单测，纯 JVM。
 *
 * 钉住报告头那一句话的口径：
 *  1. 取**出现次数最多**的原因，并列时按原因文本字典序取第一条；
 *  2. 原因先 trim 两端再计数，纯空白不算原因；
 *  3. 已交付条目（error = null）不参与归并；一条原因都没有时返回 null，
 *     由调用方回落引擎快照的原因。
 */
class S2EvalFailureReasonTest {

    private fun outcome(id: String, error: String?) =
        S2Usability.Outcome(id, "会话-" + id, null, 0L, error)

    @Test
    fun emptyMapReturnsNull() {
        assertNull(S2EvalRunner.localFailureReason(emptyMap()))
    }

    @Test
    fun allDeliveredReturnsNull() {
        val outcomes = mapOf(
            "a" to outcome("a", null),
            "b" to outcome("b", null)
        )
        assertNull(S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun blankErrorsReturnNull() {
        val outcomes = mapOf(
            "a" to outcome("a", ""),
            "b" to outcome("b", "   "),
            "c" to outcome("c", "\t")
        )
        assertNull(S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun singleReasonIsReturned() {
        val outcomes = mapOf("a" to outcome("a", "prefill 解码失败"))
        assertEquals("prefill 解码失败", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun modeWinsOverLexicographicOrder() {
        val outcomes = mapOf(
            "a" to outcome("a", "z-原因"),
            "b" to outcome("b", "z-原因"),
            "c" to outcome("c", "a-原因")
        )
        assertEquals("z-原因", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun tiePicksLexicographicallyFirst() {
        val outcomes = mapOf(
            "a" to outcome("a", "端侧推理超时"),
            "b" to outcome("b", "prefill 解码失败")
        )
        assertEquals("prefill 解码失败", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun reasonsAreTrimmedBeforeCounting() {
        val outcomes = mapOf(
            "a" to outcome("a", " prefill 解码失败 "),
            "b" to outcome("b", "prefill 解码失败"),
            "c" to outcome("c", "端侧推理超时")
        )
        assertEquals("prefill 解码失败", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun deliveredEntriesAreIgnored() {
        val outcomes = mapOf(
            "a" to outcome("a", null),
            "b" to outcome("b", null),
            "c" to outcome("c", "端侧推理超时")
        )
        assertEquals("端侧推理超时", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun blankErrorDoesNotOutvoteRealOne() {
        val outcomes = mapOf(
            "a" to outcome("a", "   "),
            "b" to outcome("b", "  "),
            "c" to outcome("c", "prefill 解码失败")
        )
        assertEquals("prefill 解码失败", S2EvalRunner.localFailureReason(outcomes))
    }

    @Test
    fun twentySameReasonsMergeToOne() {
        val outcomes = (1..20).associate { i ->
            val id = "c" + i
            id to outcome(id, "prefill 解码失败")
        }
        assertEquals("prefill 解码失败", S2EvalRunner.localFailureReason(outcomes))
    }
}
