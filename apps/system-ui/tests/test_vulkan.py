import ctypes
import unittest
from unittest import mock

import vulkan


class VulkanWrapperTests(unittest.TestCase):
    def test_device_layout_is_fixed_width(self):
        self.assertEqual(ctypes.sizeof(vulkan._Device), 4 * 5 + 256 + 256 + 64)

    def test_vendor_mapping(self):
        amd = vulkan.Device(0x1002, 1, 1, 2, 2, "AMD")
        intel = vulkan.Device(0x8086, 2, 1, 2, 1, "Intel")
        other = vulkan.Device(0x1234, 3, 1, 2, 0, "Other")
        self.assertEqual(amd.vendor, "amd")
        self.assertEqual(intel.vendor, "intel")
        self.assertEqual(other.vendor, "other")
        self.assertTrue(amd.is_supported_vendor)
        self.assertTrue(intel.is_supported_vendor)
        self.assertFalse(other.is_supported_vendor)

    def test_invalid_vendor_filter_is_rejected_before_native_load(self):
        with self.assertRaises(ValueError):
            vulkan.enumerate_devices(("nvidia",))

    def test_ctypes_result_is_filtered(self):
        values = (vulkan._Device * 16)()
        values[0].vendor_id = 0x1002
        values[0].device_name = b"AMD test"
        values[1].vendor_id = 0x8086
        values[1].device_name = b"Intel test"
        values[2].vendor_id = 0x1234
        values[2].device_name = b"Other test"

        class FakeLib:
            def urv_enumerate_devices(self, output, capacity, count):
                for i in range(3):
                    output[i] = values[i]
                count._obj.value = 3
                return 0

            def urv_last_error(self):
                return b""

        with mock.patch.object(vulkan, "_load", return_value=FakeLib()):
            devices = vulkan.enumerate_devices(("amd", "intel"))
        self.assertEqual([item.vendor for item in devices], ["amd", "intel"])


if __name__ == "__main__":
    unittest.main()
