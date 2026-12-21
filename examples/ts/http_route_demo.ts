// TypeScript reusing CFabric's language-agnostic CF_RT_GROUP_HTTP CORE runtime.
// Run: ./cfabric examples/ts/http_route_demo.ts

console.log(cf_http.route_match("/compute/prime/{n}", "/compute/prime/999983"));
console.log(cf_http.route_match("/compute/prime/{n}", "/health"));
console.log(cf_http.query_get("/search?lang=ts&engine=cfabric", "lang"));
console.log(cf_http.query_get("/search?lang=ts&engine=cfabric", "engine"));
