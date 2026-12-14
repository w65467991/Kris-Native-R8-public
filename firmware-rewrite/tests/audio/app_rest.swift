// What MicWire.swift and Envelope.swift name from the rest of the app and this test never reaches.
public struct LensIdent { var isLensNative: Bool; var revision: Int; var name: String = "" }
public enum LensTestOps { static let firstRevision = 101 }      // the app's own value (GlassesKit Lens/LensTestOps.swift)
public enum GlassesError: Error { case malformed(String), timeout(String) }
