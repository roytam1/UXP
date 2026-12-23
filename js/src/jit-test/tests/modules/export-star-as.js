// Test |export * as ns from "mod"|.

"use strict";

load(libdir + "asserts.js");
load(libdir + "dummyModuleResolveHook.js");

function add(name, source) {
    return moduleRepo[name] = parseModule(source);
}

function run(m) {
    m.declarationInstantiation();
    m.evaluation();
    return m;
}

function value(m, name) {
    return getModuleEnvironmentValue(m, name);
}

add("a", "export let x = 1; export let y = 2; export function setX(v) { x = v; } export default 3;");

// The exported name is a namespace object, with the default export in it.
add("b", "export * as ns from 'a';");
let m = run(add("import", "import { ns } from 'b'; export { ns }; export let sum = ns.x + ns.y + ns.default;"));
assertEq(value(m, "sum"), 6);
assertEq(Object.prototype.toString.call(value(m, "ns")), "[object Module]");
assertEq(Reflect.ownKeys(value(m, "ns")).slice(0, 4).join(), "default,setX,x,y");

// It is the same object as the one |import *| gives, by whatever way.
m = run(add("identity", `
    import * as direct from 'a';
    import { ns } from 'b';
    import * as all from 'b';
    export let same = direct === ns && all.ns === ns;
    export let keys = Object.keys(all).join();
`));
assertEq(value(m, "same"), true);
assertEq(value(m, "keys"), "ns");

// It does not create a local binding.
m = run(add("nolocal", "export * as unbound from 'a'; export let type = typeof unbound;"));
assertEq(value(m, "type"), "undefined");
run(add("noclash", "export * as ns from 'a'; let ns = 1;"));

// Bindings are live, and read-only for the importer.
m = run(add("live", `
    import { ns } from 'b';
    ns.setX(10);
    export let x = ns.x;
    export let error;
    try { ns = 1; } catch (e) { error = e.name; }
`));
assertEq(value(m, "x"), 10);
assertEq(value(m, "error"), "TypeError");

// Any identifier name will do, |default| included.
add("names", "export * as default from 'a'; export * as if from 'a'; export * as as from 'a'; export * as from from 'a';");
m = run(add("names-user", `
    import d, { if as i, as, from } from 'names';
    export let ok = d === i && as === from && d === as && d.y === 2;
`));
assertEq(value(m, "ok"), true);

// Through |export *| and renaming re-exports.
add("star", "export * from 'b';");
add("rename", "export { ns as renamed } from 'star';");
add("reexport", "import { renamed } from 'rename'; export { renamed as again };");
m = run(add("chain", `
    import { ns } from 'star';
    import { renamed } from 'rename';
    import { again } from 'reexport';
    export let ok = ns === renamed && ns === again && ns.y === 2;
`));
assertEq(value(m, "ok"), true);

// The same namespace by two ways is not ambiguous, two namespaces are.
add("b2", "export * as ns from 'a';");
add("both", "export * from 'b'; export * from 'b2';");
m = run(add("both-user", "import { ns } from 'both'; export let y = ns.y;"));
assertEq(value(m, "y"), 2);
add("other", "export let x = 1;");
add("b3", "export * as ns from 'other';");
add("ambiguous", "export * from 'b'; export * from 'b3';");
m = add("ambiguous-user", "import { ns } from 'ambiguous';");
assertThrowsInstanceOf(() => m.declarationInstantiation(), SyntaxError);

// A module which exports its own namespace.
add("self", "export * as me from 'self'; export let z = 5;");
m = run(add("self-user", `
    import * as all from 'self';
    import { me } from 'self';
    export let ok = me === all && me.me === me && me.me.z === 5;
`));
assertEq(value(m, "ok"), true);

// Two modules which export each other's namespace.
add("cycle1", "export * as two from 'cycle2'; export let one = 1;");
add("cycle2", "export * as one from 'cycle1'; export let two = 2;");
m = run(add("cycle-user", `
    import { two } from 'cycle1';
    import { one } from 'cycle2';
    export let ok = two.one === one && one.two === two && one.one === 1 && two.two === 2;
`));
assertEq(value(m, "ok"), true);

// In this cycle 'early' is linked while 'late' has not been reached yet.
m = add("late-main", "import { get } from 'early'; export * as late from 'late'; export let got = get;");
add("early", "import { late } from 'late-main'; export function get() { return late.v; }");
add("late", "export let v = 7;");
run(m);
assertEq(value(m, "got")(), 7);

// Names in a namespace are in the temporal dead zone until evaluated.
add("tdz1", "import { get } from 'tdz2'; export * as ns from 'tdz1'; export let v = get;");
add("tdz2", "import { ns } from 'tdz1'; ns.v; export function get() {}");
moduleRepo["tdz1"].declarationInstantiation();
assertThrowsInstanceOf(() => moduleRepo["tdz1"].evaluation(), ReferenceError);

// Errors.
m = add("missing", "import { nope } from 'b';");
assertThrowsInstanceOf(() => m.declarationInstantiation(), SyntaxError);

// Importing from a module whose evaluation threw rethrows the error.
add("throws", "export * as me from 'throws'; export let v = 1; throw new RangeError();");
assertThrowsInstanceOf(() => run(parseModule("import 'throws';")), RangeError);
assertThrowsInstanceOf(() => run(parseModule("import { me } from 'throws';")), RangeError);
assertThrowsInstanceOf(() => run(parseModule("import * as ns from 'throws';")), RangeError);
assertThrowsInstanceOf(() => run(parseModule("export * as ns from 'throws';")), RangeError);

// The hidden binding which holds the namespace is not visible.
assertEq(getModuleEnvironmentNames(moduleRepo["a"]).includes("*namespace*"), false);

// Hot access, for the JITs.
m = run(add("hot", `
    import { ns } from 'b';
    function f() { return ns.y; }
    export let total = 0;
    for (let i = 0; i < 5000; i++)
        total += f();
`));
assertEq(value(m, "total"), 10000);
