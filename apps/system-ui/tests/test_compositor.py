import unittest

from compositor import (
    Compositor,
    DisplayCapabilities,
    HardwarePlane,
    Surface,
    Transform,
)


class CompositorTests(unittest.TestCase):
    def surface(self, surface_id, **kwargs):
        values = {
            "surface_id": surface_id,
            "buffer_handle": 1000 + surface_id,
            "width": 100,
            "height": 50,
            "pixel_format": "XR24",
        }
        values.update(kwargs)
        return Surface(**values)

    def test_collects_bottom_to_top_and_stably_orders_equal_z(self):
        with Compositor(DisplayCapabilities()) as compositor:
            compositor.submit(self.surface(3, z=5))
            compositor.submit(self.surface(1, z=-1))
            compositor.submit(self.surface(2))
            compositor.submit(self.surface(4))
            compositor.submit(self.surface(2, z=0, buffer_handle=2002))
            self.assertEqual([s.surface_id for s in compositor.collect()], [1, 2, 4, 3])

    def test_transformed_bounds_are_computed_by_native_library(self):
        surface = self.surface(
            1, transform=Transform(x=7, y=11, scale_x=2, scale_y=3, rotation=90)
        )
        self.assertEqual(surface.bounds, (7, 11, 150, 200))
        with Compositor(DisplayCapabilities()) as compositor:
            compositor.submit(surface)
            self.assertEqual(compositor.build_frame().layers[0].bounds,
                             (7.0, 11.0, 150.0, 200.0))

    def test_assigns_compatible_hardware_plane_and_gpu_fallback(self):
        plane = HardwarePlane(
            9, formats=("XR24",), rotations=(0, 90), min_scale=0.5,
            max_scale=2.0, min_z=1, max_z=10, blending=True,
        )
        with Compositor(DisplayCapabilities((plane,), gpu_available=True)) as compositor:
            compositor.submit(self.surface(1, z=2))
            compositor.submit(self.surface(2, alpha=0.5))
            plan = compositor.build_frame()
            self.assertEqual([(d.surface.surface_id, d.path) for d in plan.layers],
                             [(2, "gpu"), (1, "hardware")])
            self.assertEqual(plan.layers[1].plane_id, 9)
            self.assertEqual([s.surface_id for s in plan.gpu_layers], [2])

    def test_one_hardware_plane_cannot_be_assigned_to_two_surfaces(self):
        plane = HardwarePlane(1, formats=("XR24",))
        with Compositor(DisplayCapabilities((plane,), gpu_available=True)) as compositor:
            compositor.submit(self.surface(1))
            compositor.submit(self.surface(2, z=1))
            self.assertEqual([item.path for item in compositor.build_frame().layers],
                             ["hardware", "gpu"])

    def test_marks_layer_unavailable_without_plane_or_gpu(self):
        with Compositor(DisplayCapabilities(gpu_available=False)) as compositor:
            compositor.submit(self.surface(1))
            self.assertEqual([s.surface_id for s in compositor.build_frame().unavailable_layers],
                             [1])

    def test_remove_reports_presence(self):
        with Compositor(DisplayCapabilities()) as compositor:
            compositor.submit(self.surface(1))
            self.assertTrue(compositor.remove(1))
            self.assertFalse(compositor.remove(1))
            self.assertEqual(compositor.collect(), ())

    def test_rejects_invalid_surface_transform_and_format(self):
        with self.assertRaises(ValueError):
            Transform(scale_x=0)
        with self.assertRaises(ValueError):
            self.surface(1, alpha=1.5)
        with self.assertRaises(ValueError):
            self.surface(1, width=0)
        with self.assertRaises(ValueError):
            self.surface(1, pixel_format="RGB")


if __name__ == "__main__":
    unittest.main()
