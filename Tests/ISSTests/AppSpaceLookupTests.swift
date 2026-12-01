import XCTest
import ISS

// Unit tests for iss_find_space_in_display_list, using hand-built dictionaries
// shaped like CGSCopyManagedDisplaySpaces() output. No permissions required.

private func space(_ id: UInt64) -> [String: Any] {
  ["id64": NSNumber(value: id)]
}

private func display(_ identifier: String, current: UInt64, spaces: [UInt64]) -> [String: Any] {
  [
    "Display Identifier": identifier,
    "Current Space": space(current),
    "Spaces": spaces.map(space),
  ]
}

final class AppSpaceLookupTests: XCTestCase {

  private let displays: [[String: Any]] = [
    display("AAAA-MAIN", current: 11, spaces: [10, 11, 12]),
    display("BBBB-EXTERNAL", current: 20, spaces: [20, 21, 22, 23]),
  ]

  private func lookup(_ spaceID: UInt64) -> (info: ISSSpaceInfo, index: UInt32)? {
    var info = ISSSpaceInfo()
    var index: UInt32 = 0
    guard iss_find_space_in_display_list(displays as CFArray, spaceID, &info, &index) else {
      return nil
    }
    return (info, index)
  }

  private func displayID(_ info: ISSSpaceInfo) -> String {
    withUnsafeBytes(of: info.displayID) { raw in
      String(cString: raw.bindMemory(to: CChar.self).baseAddress!)
    }
  }

  func testFindsSpaceOnMainDisplay() throws {
    let result = try XCTUnwrap(lookup(12))
    XCTAssertEqual(result.index, 2)
    XCTAssertEqual(result.info.currentIndex, 1)
    XCTAssertEqual(result.info.spaceCount, 3)
    XCTAssertEqual(displayID(result.info), "AAAA-MAIN")
  }

  func testFindsSpaceOnExternalDisplay() throws {
    let result = try XCTUnwrap(lookup(22))
    XCTAssertEqual(result.index, 2)
    XCTAssertEqual(result.info.currentIndex, 0)
    XCTAssertEqual(result.info.spaceCount, 4)
    XCTAssertEqual(displayID(result.info), "BBBB-EXTERNAL")
  }

  func testUnknownSpaceIsNotFound() {
    XCTAssertNil(lookup(99))
    XCTAssertNil(lookup(0))
  }
}
