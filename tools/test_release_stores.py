"""The stores that free a guest spin lock get release order at build time, in every copy, and nothing else changes."""
import unittest

import build_android as build


class ReleaseStoreTests(unittest.TestCase):
    PLAIN = b"    MEM32(ecx) = 0; /* 0x008FE249: mov dword ptr [ecx], 0 */\n"
    OTHER = b"    MEM32(ecx) = 0; /* 0x008FE250: mov dword ptr [ecx], 0 */\n"

    def test_every_copy_is_released_and_other_stores_stay(self):
        applied = set()
        text = build.release_stores(self.PLAIN + self.OTHER + self.PLAIN, applied)
        self.assertEqual(text.count(b"__atomic_store_n((uint32_t *)&MEM32(ecx), 0u, __ATOMIC_RELEASE); /* 0x008FE249:"), 2)
        self.assertIn(self.OTHER, text)
        self.assertEqual(applied, {("release", 0x008FE249)})

    def test_unknown_form_stops_the_build(self):
        with self.assertRaises(ValueError):
            build.release_stores(self.PLAIN.replace(b"ecx) = 0", b"eax) = 0"), set())

    def test_a_lost_store_stops_the_build(self):
        applied = {*build.NATIVE_KERNELS, *build.NATIVE_BLOCKS, *(("release", a) for a in build.RELEASE_STORES)}
        build.check_native_applied(applied)
        with self.assertRaises(ValueError):
            build.check_native_applied(applied - {("release", 0x0053C3B5)})


if __name__ == "__main__":
    unittest.main()
