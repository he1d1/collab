import ExtensionFoundation
import FSKit

@main
struct CollabExtension: UnaryFileSystemExtension {
    let fileSystem = CollabFileSystem()
}
