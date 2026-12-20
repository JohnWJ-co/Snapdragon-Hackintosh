import CoreGraphics
import Foundation

public let radiusPresets: [CGFloat] = [12, 16, 20]
public let defaultRadius: CGFloat = 16

public func clampedRadius(_ radius: CGFloat, in size: CGSize) -> CGFloat {
    let halfMin = min(size.width, size.height) / 2
    guard halfMin > 0 else { return 0 }
    return max(0, min(radius, halfMin))
}

/// Path filled with the even-odd rule: the area of `size` outside the rounded rect.
public func maskPath(in size: CGSize, radius: CGFloat) -> CGPath {
    let r = clampedRadius(radius, in: size)
    let path = CGMutablePath()
    guard size.width > 0, size.height > 0 else { return path }
    path.addRect(CGRect(origin: .zero, size: size))
    if r > 0 {
        path.addRoundedRect(in: CGRect(origin: .zero, size: size), cornerWidth: r, cornerHeight: r)
    }
    return path
}
