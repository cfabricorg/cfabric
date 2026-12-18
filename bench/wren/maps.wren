var names = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta"]
var m = {}
for (name in names) {
  m[name] = 0
}
var fixed = {"red": 1, "green": 2, "blue": 3}
var total = 0
for (i in 1..600000) {
  var k = names[i % 8]
  m[k] = m[k] + 1
  if (m.containsKey(k)) {
    total = total + m[k]
  }
  fixed["green"] = fixed["green"] + 1
  total = total + fixed["green"] + fixed["blue"]
}
System.print(m.count)
System.print(total)
System.print(m["gamma"])
System.print(m["missing"])
System.print(fixed["green"])
