enum ContentRootPolicy {
    static func monitoredRoots(indexRoots: [String], contentRoots: [String], contentEnabled: Bool) -> [String] {
        var roots = indexRoots
        if contentEnabled {
            for root in contentRoots where !roots.contains(root) { roots.append(root) }
        }
        return roots
    }

    static func runtimeRoots(useMainIndexRoots: Bool,
                             indexRoots: [String],
                             customRoots: [String]) -> [String] {
        useMainIndexRoots ? indexRoots : customRoots
    }
}
