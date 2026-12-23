/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/********** Intl.ListFormat **********/

/**
 * ListFormat internal properties.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.3.3.
 */
var listFormatInternalProperties = {
    localeData: listFormatLocaleData,
    relevantExtensionKeys: [],
};

function listFormatLocaleData() {
    // ListFormat doesn't support any extension keys.
    return {};
}

/**
 * Compute an internal properties object from |lazyListFormatData|.
 */
function resolveListFormatInternals(lazyListFormatData) {
    assert(IsObject(lazyListFormatData), "lazy data not an object?");

    var internalProps = std_Object_create(null);

    var ListFormat = listFormatInternalProperties;

    // Steps 7-8.
    const r = ResolveLocale("ListFormat",
                            lazyListFormatData.requestedLocales,
                            lazyListFormatData.opt,
                            ListFormat.relevantExtensionKeys,
                            ListFormat.localeData);

    // Steps 9-10.
    internalProps.locale = r.locale;

    // Step 11.
    assert(r.locale === r.dataLocale,
           "resolved locale matches the resolved data-locale when no extension-keys are present");

    // Step 13.
    internalProps.type = lazyListFormatData.type;

    // Step 15.
    internalProps.style = lazyListFormatData.style;

    return internalProps;
}

/**
 * Returns an object containing the ListFormat internal properties of |obj|,
 * or throws a TypeError if |obj| isn't ListFormat-initialized.
 */
function getListFormatInternals(obj) {
    assert(IsObject(obj), "getListFormatInternals called with non-object");
    assert(IsListFormat(obj), "getListFormatInternals called with non-ListFormat");

    var internals = getIntlObjectInternals(obj);
    assert(internals.type === "ListFormat", "bad type escaped getIntlObjectInternals");

    var internalProps = maybeInternalProperties(internals);
    if (internalProps)
        return internalProps;

    internalProps = resolveListFormatInternals(internals.lazyData);
    setInternalProperties(internals, internalProps);
    return internalProps;
}

/**
 * Initializes an object as a ListFormat.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.1.1.
 */
function InitializeListFormat(listFormat, locales, options) {
    assert(IsObject(listFormat), "InitializeListFormat called with non-object");
    assert(IsListFormat(listFormat), "InitializeListFormat called with non-ListFormat");

    // Lazy ListFormat data has the following structure:
    //
    //   {
    //     requestedLocales: List of locales,
    //     type: "conjunction" / "disjunction" / "unit",
    //     style: "long" / "short" / "narrow",
    //
    //     opt: // opt object computed in InitializeListFormat
    //       {
    //         localeMatcher: "lookup" / "best fit",
    //       }
    //   }
    const lazyListFormatData = std_Object_create(null);

    // Step 1.
    let requestedLocales = CanonicalizeLocaleList(locales);
    lazyListFormatData.requestedLocales = requestedLocales;

    // Steps 2-3.
    if (options === undefined)
        options = std_Object_create(null);
    else
        options = ToObject(options);

    // Step 4.
    let opt = new Record();

    // Steps 5-6.
    let matcher = GetOption(options, "localeMatcher", "string", ["lookup", "best fit"], "best fit");
    opt.localeMatcher = matcher;

    lazyListFormatData.opt = opt;

    // Step 8.
    const type = GetOption(options, "type", "string",
                           ["conjunction", "disjunction", "unit"], "conjunction");
    lazyListFormatData.type = type;

    // Step 10.
    const style = GetOption(options, "style", "string", ["long", "short", "narrow"], "long");
    lazyListFormatData.style = style;

    initializeIntlObject(listFormat, "ListFormat", lazyListFormatData);
}

/**
 * Returns the subset of the given locale list for which this locale list has a
 * matching (possibly fallback) locale.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.3.2.
 */
function Intl_ListFormat_supportedLocalesOf(locales /*, options*/) {
    var options = arguments.length > 1 ? arguments[1] : undefined;

    // Step 1.
    var availableLocales = "ListFormat";

    // Step 2.
    let requestedLocales = CanonicalizeLocaleList(locales);

    // Step 3.
    return SupportedLocales(availableLocales, requestedLocales, options);
}

/**
 * Function to be bound and returned by Intl.ListFormat.prototype.format.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.1.4.
 */
function listFormatFormatToBind(list) {
    return intl_FormatList(this, list, /* formatToParts = */ false);
}

/**
 * Returns a function bound to this ListFormat that returns a String value
 * representing the list formatted according to the effective locale and the
 * formatting options of this ListFormat.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.4.3.
 */
function Intl_ListFormat_format_get() {
    // Steps 1-2.
    if (!IsObject(this) || !IsListFormat(this))
        ThrowTypeError(JSMSG_INTL_OBJECT_NOT_INITED, "ListFormat", "format", "ListFormat");

    var internals = getListFormatInternals(this);

    // Step 4.
    if (internals.boundFormat === undefined) {
        // Steps 4.a-b.
        var F = callFunction(FunctionBind, listFormatFormatToBind, this);

        // Step 4.c.
        internals.boundFormat = F;
    }

    // Step 5.
    return internals.boundFormat;
}
_SetCanonicalName(Intl_ListFormat_format_get, "get format");

/**
 * Spec: ECMAScript 402 API, ListFormat, 1.4.4.
 */
function Intl_ListFormat_formatToParts(list) {
    // Steps 1-2.
    if (!IsObject(this) || !IsListFormat(this))
        ThrowTypeError(JSMSG_INTL_OBJECT_NOT_INITED, "ListFormat", "formatToParts", "ListFormat");

    // Ensure the ListFormat internals are resolved.
    getListFormatInternals(this);

    // Step 3.
    return intl_FormatList(this, list, /* formatToParts = */ true);
}

/**
 * Returns the resolved options for a ListFormat object.
 *
 * Spec: ECMAScript 402 API, ListFormat, 1.4.5.
 */
function Intl_ListFormat_resolvedOptions() {
    if (!IsObject(this) || !IsListFormat(this)) {
        ThrowTypeError(JSMSG_INTL_OBJECT_NOT_INITED, "ListFormat", "resolvedOptions",
                       "ListFormat");
    }

    var internals = getListFormatInternals(this);

    // Steps 4-6.
    var result = {
        locale: internals.locale,
        type: internals.type,
        style: internals.style,
    };

    // Step 7.
    return result;
}