package app.onenode.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class PairingEngineTest {
    private val fpS = ByteArray(32) { 0x11 }
    private val fpR = ByteArray(32) { 0x22 }

    private fun senderNonce(i: Int) = ByteArray(16) { i.toByte() }
    private fun receiverNonce(i: Int) = ByteArray(16) { (0x80 + i).toByte() }

    private fun pair(pinS: Int, pinR: Int, fpSR: ByteArray = fpR, fpRS: ByteArray = fpS): Pair<PairingEngine, PairingEngine> {
        val s = PairingEngine(PairingEngine.Role.SENDER, pinS, fpS, fpSR, ::senderNonce)
        val r = PairingEngine(PairingEngine.Role.RECEIVER, pinR, fpRS, fpR, ::receiverNonce)
        return s to r
    }

    // The test vector of PROTOCOL.md 5.5. Same numbers as the desktop tests, so both implementations agree.
    @Test fun matchesTheDesktopTestVector() {
        val s = PairingEngine(PairingEngine.Role.SENDER, 482913, fpS, fpR, ::senderNonce)
        val r = PairingEngine(PairingEngine.Role.RECEIVER, 482913, fpS, fpR, ::receiverNonce)

        val commitsS = HashMap<Int, String>()
        val commitsR = HashMap<Int, String>()
        for (round in 0 until 20) {
            val cs = s.makeMessage()
            commitsS[round] = cs.getString("commit")
            assertTrue(r.accept(cs))
            val cr = r.makeMessage()
            commitsR[round] = cr.getString("commit")
            assertTrue(s.accept(cr))
            val os = s.makeMessage()
            assertTrue(r.accept(os))
            val or = r.makeMessage()
            assertTrue(s.accept(or))
        }
        assertEquals(PairingEngine.Action.DONE, s.action())
        assertEquals(PairingEngine.Action.DONE, r.action())

        assertEquals("3e23638d7e1e2a139c037a4767f57c7a2c4e59798b3f5e224192ffb236821d12", commitsS[0])
        assertEquals("07fee9d1ea6c65e0aa9fcb0575a1ea8304424f42340c981d739599905f74900c", commitsS[1])
        assertEquals("f2d4ba0d8b9dd299d732c5c747805771e3fbf7e6122ab8c56ee8afc95d49b4fc", commitsS[19])
        assertEquals("ac6e85ca5439162e33edfa99ff5611e1af74c20e83a1aa16924410dc177b6e22", commitsR[0])
        assertEquals("21b3d852b8480617fca6bf819df79032c21e1b10ed889eebe98d11bff8766d69", commitsR[1])
        assertEquals("a0628e1f58aa5f6dbe383d6e0129d0c1944f6e98ffbbd097e64b5262cc347c12", commitsR[19])
    }

    // runs the whole exchange in memory; returns true when both finished
    private fun run(s: PairingEngine, r: PairingEngine): Boolean {
        repeat(20) {
            if (!r.accept(s.makeMessage())) return false
            if (!s.accept(r.makeMessage())) return false
            if (!r.accept(s.makeMessage())) return false
            if (!s.accept(r.makeMessage())) return false
        }
        return s.action() == PairingEngine.Action.DONE && r.action() == PairingEngine.Action.DONE
    }

    @Test fun samePinPairs() {
        val (s, r) = pair(123456, 123456)
        assertTrue(run(s, r))
    }

    @Test fun randomNoncesPairToo() {
        val s = PairingEngine(PairingEngine.Role.SENDER, 7, fpS, fpR)
        val r = PairingEngine(PairingEngine.Role.RECEIVER, 7, fpS, fpR)
        assertTrue(run(s, r))
    }

    @Test fun wrongPinNeverGetsThrough() {
        for (wrong in listOf(123457, 0, 999999, 123456 xor 1, 123456 xor (1 shl 19))) {
            val (s, r) = pair(123456, wrong)
            assertFalse("pin $wrong", run(s, r))
        }
    }

    @Test fun manyWrongPinsAllFail() {
        var passed = 0
        for (i in 0 until 2000) {
            val s = PairingEngine(PairingEngine.Role.SENDER, i, fpS, fpR)
            val r = PairingEngine(PairingEngine.Role.RECEIVER, (i * 7919 + 13) % 1_000_000, fpS, fpR)
            if (i != (i * 7919 + 13) % 1_000_000 && run(s, r)) passed++
        }
        assertEquals(0, passed)
    }

    // a device in the middle shows each side its own certificate: the two sides see different fingerprints
    @Test fun differentFingerprintsFailEvenWithTheRightPin() {
        val other = ByteArray(32) { 0x33 }
        val (s, r) = pair(555555, 555555, fpSR = other) // the sender believes the receiver is "other"
        assertFalse(run(s, r))
    }

    @Test fun outOfOrderAndWrongRoundFail() {
        val (s, r) = pair(1, 1)
        val c0 = s.makeMessage()
        // the receiver expects a commit; an "open" is out of order
        val o = org.json.JSONObject().put("v", 2).put("type", "pair_open").put("round", 0).put("nonce", "00".repeat(16))
        assertFalse(r.accept(o))
        assertEquals(PairingEngine.Action.FAILED, r.action())

        val (s2, r2) = pair(1, 1)
        val c = s2.makeMessage().put("round", 1)
        assertFalse(r2.accept(c))
        assertTrue(c0.getString("type") == "pair_commit" && s.action() == PairingEngine.Action.EXPECT_COMMIT)
    }

    @Test fun malformedFieldsFail() {
        for (bad in listOf(
            org.json.JSONObject().put("v", 2).put("type", "pair_commit").put("round", 0).put("commit", "ABCD"),
            org.json.JSONObject().put("v", 2).put("type", "pair_commit").put("round", 0).put("commit", "AB".repeat(32)),
            org.json.JSONObject().put("v", 2).put("type", "pair_commit").put("round", "0").put("commit", "ab".repeat(32)),
            org.json.JSONObject().put("v", 1).put("type", "pair_commit").put("round", 0).put("commit", "ab".repeat(32)),
            org.json.JSONObject().put("type", "pair_commit").put("round", 0).put("commit", "ab".repeat(32)),
        )) {
            val r = PairingEngine(PairingEngine.Role.RECEIVER, 1, fpS, fpR)
            assertFalse(bad.toString(), r.accept(bad))
        }
    }

    @Test fun invalidSetupStartsFailed() {
        assertEquals(PairingEngine.Action.FAILED, PairingEngine(PairingEngine.Role.SENDER, -1, fpS, fpR).action())
        assertEquals(PairingEngine.Action.FAILED, PairingEngine(PairingEngine.Role.SENDER, 1_000_000, fpS, fpR).action())
        assertEquals(PairingEngine.Action.FAILED, PairingEngine(PairingEngine.Role.SENDER, 1, ByteArray(5), fpR).action())
    }

    @Test fun pinHelpers() {
        assertEquals("000 042", PairingEngine.formatPin(42))
        assertEquals("482 913", PairingEngine.formatPin(482913))
        assertEquals(482913, PairingEngine.parsePin("482913"))
        assertEquals(482913, PairingEngine.parsePin("482 913"))
        assertEquals(42, PairingEngine.parsePin("000042"))
        for (bad in listOf("", "12345", "1234567", "12a456", "-12345", "12-456")) assertNull(bad, PairingEngine.parsePin(bad))
        repeat(1000) { assertTrue(PairingEngine.generatePin() in 0..999_999) }
    }
}
