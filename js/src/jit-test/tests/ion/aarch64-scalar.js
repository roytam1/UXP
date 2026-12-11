// |jit-test| --ion-offthread-compile=off

if (!getJitCompilerOptions()["ion.enable"] ||
    !getJitCompilerOptions()["baseline.enable"])
    quit();

setJitCompilerOption("ion.warmup.trigger", 10);

function add(a, b) { return [inIon(), a + b]; }
function multiply(a, b) { return [inIon(), a * b]; }
function divide(a, b) { return [inIon(), a / b]; }
function remainder(a, b) { return [inIon(), a % b]; }

for (let i = 0; i < 40; i++) {
    add(i, 7);
    multiply(i + 1, 7);
    divide(42 * i, 7);
    remainder(i, 7);
}

for (const operation of [add, multiply, divide, remainder])
    assertEq(operation(42, 7)[0], true);

assertEq(add(2147483647, 1)[1], 2147483648);
assertEq(multiply(-1, 0)[1], -0);
assertEq(divide(5, 2)[1], 2.5);
assertEq(remainder(-6, 3)[1], -0);

function dispatch(i) {
    switch (i) {
      case -2: return "negative two";
      case -1: return "negative one";
      case 0: return "zero";
      case 1: return "one";
      case 2: return "two";
      default: return "other";
    }
}

const cases = ["negative two", "negative one", "zero", "one", "two"];
for (let i = 0; i < 40; i++)
    assertEq(dispatch(i % 5 - 2), cases[i % 5]);
assertEq(dispatch(1.5), "other");

function readProperty(object) { return object.x; }

for (let i = 0; i < 40; i++)
    assertEq(readProperty({ x: i }), i);
assertEq(readProperty({ y: 0, get x() { return "getter"; } }), "getter");

function round(x) { return [inIon(), Math.round(x)]; }
for (let i = 0; i < 40; i++)
    assertEq(round(i + 0.2)[1], i);
assertEq(round(0.2)[0], true);
assertEq(round(-0.5)[1], -0);
assertEq(round(-0.5000000000000001)[1], -1);
assertEq(round(-1.5)[1], -1);
assertEq(round(0.49999999999999994)[1], 0);

if (typeof SharedArrayBuffer === "function") {
    function addByte(array, value) { return [inIon(), Atomics.add(array, 0, value)]; }
    function exchangeByte(array, value) { return Atomics.exchange(array, 0, value); }
    function compareByte(array, old, value) { return Atomics.compareExchange(array, 0, old, value); }
    const bytes = new Int8Array(new SharedArrayBuffer(8));
    for (let i = 0; i < 40; i++) {
        assertEq(addByte(bytes, 0)[1], 0);
        assertEq(exchangeByte(bytes, 0), 0);
        assertEq(compareByte(bytes, 0, 0), 0);
    }
    assertEq(addByte(bytes, -1)[0], true);
    assertEq(exchangeByte(bytes, -1), -1);
    assertEq(compareByte(bytes, 255, 0), -1);
    assertEq(bytes[0], 0);
}
