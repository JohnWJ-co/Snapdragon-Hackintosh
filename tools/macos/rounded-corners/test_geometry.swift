import CoreGraphics
import Foundation

@main
struct GeometryTests {
    static var failures = 0

    static func check(_ condition: Bool, _ name: String) {
        if condition {
            print("PASS \(name)")
        } else {
            print("FAIL \(name)")
            failures += 1
        }
    }

    static func inMask(_ point: CGPoint, radius: CGFloat, size: CGSize = CGSize(width: 200, height: 100)) -> Bool {
        maskPath(in: size, radius: radius).contains(point, using: .evenOdd)
    }

    static func main() {
        check(radiusPresets == [12, 16, 20], "presets are 12/16/20")
        check(defaultRadius == 16, "default radius is 16")

        check(inMask(CGPoint(x: 1, y: 1), radius: 16), "(1,1) masked with r=16")
        check(inMask(CGPoint(x: 199, y: 1), radius: 16), "top-right masked")
        check(inMask(CGPoint(x: 1, y: 99), radius: 16), "bottom-left masked")
        check(inMask(CGPoint(x: 199, y: 99), radius: 16), "bottom-right masked")
        check(!inMask(CGPoint(x: 100, y: 50), radius: 16), "center not masked")
        check(!inMask(CGPoint(x: 100, y: 2), radius: 16), "top edge midpoint not masked")
        check(!inMask(CGPoint(x: 2, y: 50), radius: 16), "left edge midpoint not masked")
        check(inMask(CGPoint(x: 3, y: 3), radius: 16), "(3,3) masked with r=16")
        check(!inMask(CGPoint(x: 3, y: 3), radius: 2), "(3,3) not masked with r=2")

        check(clampedRadius(999, in: CGSize(width: 200, height: 100)) == 50, "clamp to half min dimension")
        check(clampedRadius(-5, in: CGSize(width: 200, height: 100)) == 0, "negative radius clamps to 0")
        check(clampedRadius(16, in: .zero) == 0, "zero size clamps to 0")
        check(!inMask(CGPoint(x: 100, y: 50), radius: 999), "oversize radius still leaves center unmasked")

        if failures > 0 {
            print("FAILED \(failures)")
            exit(1)
        }
        print("OK")
    }
}
