"""PyApp entry point for the native System UI compositor core."""

from compositor import Compositor, DisplayCapabilities


def main():
    # Target integration will populate these capabilities from the display
    # backend before creating the compositor.
    with Compositor(DisplayCapabilities(gpu_available=True)) as compositor:
        plan = compositor.build_frame()
        print("Urados native System UI compositor ready ({} surfaces)".format(
            len(plan.layers)
        ))


if __name__ == "__main__":
    main()
