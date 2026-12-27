// Diagnostic tooling only. SwiftSyntax supplies byte boundaries, never types
// or code generation. Use a single process for the entire target.
import Foundation
import SwiftParser
import SwiftSyntax

struct Span: Encodable {
    let path: String
    let kind: String
    let start: Int
    let end: Int
    let first: Int
    let last: Int
    let effects: [Int]?
}

final class Index: SyntaxAnyVisitor {
    let path: String
    let locations: SourceLocationConverter
    var spans: [Span] = []

    init(path: String, tree: SourceFileSyntax) {
        self.path = path
        locations = SourceLocationConverter(fileName: path, tree: tree)
        super.init(viewMode: .sourceAccurate)
    }

    override func visitAny(_ node: Syntax) -> SyntaxVisitorContinueKind {
        // Keep enclosing types, extensions, imports and conditional branches.
        // Never remove a local declaration from inside a failing function.
        switch node.kind {
        case .functionDecl, .initializerDecl, .deinitializerDecl, .subscriptDecl,
             .variableDecl, .typeAliasDecl, .associatedTypeDecl, .enumCaseDecl:
            let start = node.positionAfterSkippingLeadingTrivia
            let end = node.endPositionBeforeTrailingTrivia
            guard start < end else { return .skipChildren }
            let effects = node.as(InitializerDeclSyntax.self)?.signature.effectSpecifiers
            spans.append(Span(path: path, kind: String(describing: node.kind),
                              start: start.utf8Offset, end: end.utf8Offset,
                              first: locations.location(for: start).line,
                              last: locations.location(for: end).line,
                              effects: effects.map { [$0.positionAfterSkippingLeadingTrivia.utf8Offset,
                                                      $0.endPositionBeforeTrailingTrivia.utf8Offset] }))
            return .skipChildren
        default:
            return .visitChildren
        }
    }
}

for path in CommandLine.arguments.dropFirst() {
    let tree = Parser.parse(source: try String(contentsOfFile: path, encoding: .utf8))
    let index = Index(path: path, tree: tree)
    index.walk(tree)
    let data = try JSONEncoder().encode(index.spans)
    print(String(decoding: data, as: UTF8.self))
}
