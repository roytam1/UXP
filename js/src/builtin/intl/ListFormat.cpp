/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Implementation of the Intl.ListFormat proposal. */

#include "builtin/intl/ListFormat.h"

#include "mozilla/Assertions.h"
#include "mozilla/UniquePtr.h"

#include <stddef.h>
#include <stdint.h>

#include "jscntxt.h"
#include "jsobj.h"

#include "builtin/intl/CommonFunctions.h"
#include "builtin/intl/ICUHeader.h"
#include "unicode/listformatter.h"
#include "unicode/unistr.h"
#include "vm/GlobalObject.h"

#include "vm/NativeObject-inl.h"

using namespace js;

using js::intl::IcuLocale;
using js::intl::StringsAreEqual;

/******************** ListFormat ********************/

const ClassOps ListFormatObject::classOps_ = {
    nullptr, /* addProperty */
    nullptr, /* delProperty */
    nullptr, /* getProperty */
    nullptr, /* setProperty */
    nullptr, /* enumerate */
    nullptr, /* resolve */
    nullptr, /* mayResolve */
    ListFormatObject::finalize
};

const Class ListFormatObject::class_ = {
    js_Object_str,
    JSCLASS_HAS_RESERVED_SLOTS(ListFormatObject::SLOT_COUNT) |
    JSCLASS_FOREGROUND_FINALIZE,
    &ListFormatObject::classOps_
};

#if JS_HAS_TOSOURCE
static bool
listFormat_toSource(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    args.rval().setString(cx->names().ListFormat);
    return true;
}
#endif

static const JSFunctionSpec listFormat_static_methods[] = {
    JS_SELF_HOSTED_FN("supportedLocalesOf", "Intl_ListFormat_supportedLocalesOf", 1, 0),
    JS_FS_END
};

static const JSFunctionSpec listFormat_methods[] = {
    JS_SELF_HOSTED_FN("resolvedOptions", "Intl_ListFormat_resolvedOptions", 0, 0),
    JS_SELF_HOSTED_FN("formatToParts", "Intl_ListFormat_formatToParts", 1, 0),
#if JS_HAS_TOSOURCE
    JS_FN(js_toSource_str, listFormat_toSource, 0, 0),
#endif
    JS_FS_END
};

static const JSPropertySpec listFormat_properties[] = {
    JS_STRING_SYM_PS(toStringTag, "Intl.ListFormat", JSPROP_READONLY),
    JS_PS_END};

/**
 * ListFormat constructor.
 * Spec: ECMAScript 402 API, ListFormat, 1.1
 */
static bool
ListFormat(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);

    // Step 1.
    if (!ThrowIfNotConstructing(cx, args, "Intl.ListFormat")) {
        return false;
    }

    // Step 2 (Inlined 9.1.14, OrdinaryCreateFromConstructor).
    RootedObject proto(cx);
    if (args.isConstructing() && !GetPrototypeFromCallableConstructor(cx, args, &proto)) {
        return false;
    }

    if (!proto) {
        proto = GlobalObject::getOrCreateListFormatPrototype(cx, cx->global());
        if (!proto) {
            return false;
        }
    }

    RootedObject listFormat(cx);
    listFormat = NewObjectWithGivenProto<ListFormatObject>(cx, proto);
    if (!listFormat) {
        return false;
    }

    listFormat->as<ListFormatObject>().setReservedSlot(ListFormatObject::INTERNALS_SLOT,
                                                       NullValue());
    listFormat->as<ListFormatObject>().setReservedSlot(ListFormatObject::ULIST_FORMAT_SLOT,
                                                       PrivateValue(nullptr));

    RootedValue locales(cx, args.get(0));
    RootedValue options(cx, args.get(1));

    // Step 3.
    if (!intl::InitializeObject(cx, listFormat, cx->names().InitializeListFormat, locales,
                                options))
    {
        return false;
    }

    args.rval().setObject(*listFormat);
    return true;
}

void
js::ListFormatObject::finalize(FreeOp* fop, JSObject* obj)
{
    MOZ_ASSERT(fop->onMainThread());

    const Value& slot =
        obj->as<ListFormatObject>().getReservedSlot(ListFormatObject::ULIST_FORMAT_SLOT);
    if (icu::ListFormatter* lf = static_cast<icu::ListFormatter*>(slot.toPrivate())) {
        delete lf;
    }
}

JSObject*
js::CreateListFormatPrototype(JSContext* cx, HandleObject Intl, Handle<GlobalObject*> global)
{
    RootedFunction ctor(cx);
    ctor = GlobalObject::createConstructor(cx, &ListFormat, cx->names().ListFormat, 0);
    if (!ctor) {
        return nullptr;
    }

    RootedObject proto(cx, GlobalObject::createBlankPrototype<PlainObject>(cx, global));
    if (!proto) {
        return nullptr;
    }

    if (!LinkConstructorAndPrototype(cx, ctor, proto)) {
        return nullptr;
    }

    if (!JS_DefineFunctions(cx, ctor, listFormat_static_methods)) {
        return nullptr;
    }

    if (!JS_DefineFunctions(cx, proto, listFormat_methods)) {
        return nullptr;
    }

    if (!JS_DefineProperties(cx, proto, listFormat_properties)) {
        return nullptr;
    }

    /*
     * Install the getter for ListFormat.prototype.format, which returns a bound
     * formatting function for the specified ListFormat object (suitable for
     * passing to methods like Array.prototype.map).
     */
    RootedValue getter(cx);
    if (!GlobalObject::getIntrinsicValue(cx, cx->global(), cx->names().ListFormatFormatGet,
                                         &getter))
    {
        return nullptr;
    }
    if (!DefineProperty(cx, proto, cx->names().format, UndefinedHandleValue,
                        JS_DATA_TO_FUNC_PTR(JSGetterOp, &getter.toObject()), nullptr,
                        JSPROP_GETTER | JSPROP_SHARED))
    {
        return nullptr;
    }

    RootedValue ctorValue(cx, ObjectValue(*ctor));
    if (!DefineProperty(cx, Intl, cx->names().ListFormat, ctorValue, nullptr, nullptr, 0)) {
        return nullptr;
    }

    return proto;
}

/**
 * Returns a new icu::ListFormatter with the locale and list formatting options
 * of the given ListFormat.
 */
static icu::ListFormatter*
GetOrCreateListFormatter(JSContext* cx, Handle<ListFormatObject*> listFormat)
{
    if (icu::ListFormatter* lf = listFormat->getListFormatter()) {
        return lf;
    }

    RootedValue value(cx);

    RootedObject internals(cx, intl::GetInternalsObject(cx, listFormat));
    if (!internals) {
        return nullptr;
    }

    if (!GetProperty(cx, internals, internals, cx->names().locale, &value)) {
        return nullptr;
    }
    JSAutoByteString locale(cx, value.toString());
    if (!locale) {
        return nullptr;
    }

    if (!GetProperty(cx, internals, internals, cx->names().type, &value)) {
        return nullptr;
    }
    RootedLinearString type(cx, value.toString()->ensureLinear(cx));
    if (!type) {
        return nullptr;
    }

    UListFormatterType uType;
    if (StringEqualsAscii(type, "conjunction")) {
        uType = ULISTFMT_TYPE_AND;
    } else if (StringEqualsAscii(type, "disjunction")) {
        uType = ULISTFMT_TYPE_OR;
    } else {
        MOZ_ASSERT(StringEqualsAscii(type, "unit"));
        uType = ULISTFMT_TYPE_UNITS;
    }

    if (!GetProperty(cx, internals, internals, cx->names().style, &value)) {
        return nullptr;
    }
    RootedLinearString style(cx, value.toString()->ensureLinear(cx));
    if (!style) {
        return nullptr;
    }

    // "long" maps onto ICU's WIDE width, not to a hand-rolled separator.
    UListFormatterWidth uWidth;
    if (StringEqualsAscii(style, "short")) {
        uWidth = ULISTFMT_WIDTH_SHORT;
    } else if (StringEqualsAscii(style, "narrow")) {
        uWidth = ULISTFMT_WIDTH_NARROW;
    } else {
        MOZ_ASSERT(StringEqualsAscii(style, "long"));
        uWidth = ULISTFMT_WIDTH_WIDE;
    }

    UErrorCode status = U_ZERO_ERROR;
    mozilla::UniquePtr<icu::ListFormatter> lf(icu::ListFormatter::createInstance(
        icu::Locale(IcuLocale(locale.ptr())), uType, uWidth, status));
    if (U_FAILURE(status)) {
        intl::ReportInternalError(cx);
        return nullptr;
    }

    listFormat->setListFormatter(lf.get());
    return lf.release();
}

/**
 * Converts |list| to an array of strings, per CreateListFromArrayLike with
 * ElementType String.
 */
static bool
GetListFromArrayLike(JSContext* cx, HandleObject list, MutableHandle<ArrayObject*> strings)
{
    uint32_t length;
    if (!GetLengthProperty(cx, list, &length)) {
        return false;
    }

    RootedArrayObject result(cx, NewDenseFullyAllocatedArray(cx, length));
    if (!result) {
        return false;
    }
    result->ensureDenseInitializedLength(cx, 0, length);

    RootedValue value(cx);
    for (uint32_t i = 0; i < length; i++) {
        if (!GetElement(cx, list, list, i, &value)) {
            return false;
        }

        // ToString rejects symbols for us.
        JSString* str = ToString<CanGC>(cx, value);
        if (!str) {
            return false;
        }

        result->initDenseElement(i, StringValue(str));
    }

    strings.set(result);
    return true;
}

/**
 * Sets |str| into |item|, widening latin1 to two-byte as ICU's UnicodeString
 * only takes char16_t here.
 */
static bool
SetUnicodeString(JSContext* cx, HandleLinearString str, icu::UnicodeString* item,
                 Vector<char16_t, 64>& scratch)
{
    size_t length = str->length();

    if (str->hasLatin1Chars()) {
        if (!scratch.resizeUninitialized(length)) {
            return false;
        }

        JS::AutoCheckCannotGC nogc;
        const JS::Latin1Char* chars = str->latin1Chars(nogc);
        for (size_t i = 0; i < length; i++) {
            scratch[i] = chars[i];
        }

        item->setTo(scratch.begin(), int32_t(length));
    } else {
        JS::AutoCheckCannotGC nogc;
        item->setTo(str->twoByteChars(nogc), int32_t(length));
    }

    return true;
}

bool
js::intl_FormatList(JSContext* cx, unsigned argc, Value* vp)
{
    CallArgs args = CallArgsFromVp(argc, vp);
    MOZ_ASSERT(args.length() == 3);
    MOZ_ASSERT(args[0].isObject());
    MOZ_ASSERT(args[2].isBoolean());

    Rooted<ListFormatObject*> listFormat(cx, &args[0].toObject().as<ListFormatObject>());

    // Obtain a cached icu::ListFormatter object.
    icu::ListFormatter* lf = GetOrCreateListFormatter(cx, listFormat);
    if (!lf) {
        return false;
    }

    // CreateListFromArrayLike, step 1: the argument must be an object.
    if (!args[1].isObject()) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_NONNULL_OBJECT,
                                  InformalValueTypeName(args[1]));
        return false;
    }

    RootedObject listObj(cx, &args[1].toObject());
    RootedArrayObject list(cx);
    if (!GetListFromArrayLike(cx, listObj, &list)) {
        return false;
    }

    size_t count = list->length();

    // icu::UnicodeString derives from UObject, whose class-scope operator new
    // hides the global placement new that mozilla::Vector depends on, so keep
    // the strings in a plain array instead of a Vector.
    mozilla::UniquePtr<icu::UnicodeString[], mozilla::DefaultDelete<icu::UnicodeString[]>>
        items(new icu::UnicodeString[count]);

    Vector<char16_t, 64> scratch(cx);
    for (size_t i = 0; i < count; i++) {
        RootedLinearString str(cx,
            list->getDenseElement(i).toString()->ensureLinear(cx));
        if (!str) {
            return false;
        }

        if (!SetUnicodeString(cx, str, &items[i], scratch)) {
            return false;
        }
    }

    UErrorCode status = U_ZERO_ERROR;
    icu::FormattedList value = lf->formatStringsToValue(items.get(), int32_t(count), status);
    if (U_FAILURE(status)) {
        intl::ReportInternalError(cx);
        return false;
    }

    if (!args[2].toBoolean()) {
        icu::UnicodeString result = value.toString(status);
        if (U_FAILURE(status)) {
            intl::ReportInternalError(cx);
            return false;
        }

        JSString* str = NewStringCopyN<CanGC>(cx, result.getBuffer(), size_t(result.length()));
        if (!str) {
            return false;
        }

        args.rval().setString(str);
        return true;
    }

    RootedArrayObject partsArray(cx, NewDenseEmptyArray(cx));
    if (!partsArray) {
        return false;
    }

    icu::UnicodeString overall = value.toString(status);
    if (U_FAILURE(status)) {
        intl::ReportInternalError(cx);
        return false;
    }

    RootedString overallResult(cx, NewStringCopyN<CanGC>(cx, overall.getBuffer(),
                                                         size_t(overall.length())));

    if (!overallResult) {
        return false;
    }

    uint32_t partIndex = 0;
    uint32_t lastEnd = 0;
    RootedObject singlePart(cx);
    RootedValue propVal(cx);

    auto addPart = [&](uint32_t start, uint32_t end,
                       ImmutablePropertyNamePtr JSAtomState::* type) -> bool {
        if (start == end) {
            return true;
        }

        singlePart = NewBuiltinClassInstance<PlainObject>(cx);
        if (!singlePart) {
            return false;
        }

        propVal.setString(cx->names().*type);
        if (!DefineProperty(cx, singlePart, cx->names().type, propVal)) {
            return false;
        }

        JSLinearString* partSubstr = NewDependentString(cx, overallResult, start, end - start);
        if (!partSubstr) {
            return false;
        }

        propVal.setString(partSubstr);
        if (!DefineProperty(cx, singlePart, cx->names().value, propVal)) {
            return false;
        }

        propVal.setObject(*singlePart);
        return DefineElement(cx, partsArray, partIndex++, propVal);
    };

    icu::ConstrainedFieldPosition cfpos;
    cfpos.constrainCategory(UFIELD_CATEGORY_LIST);

    while (value.nextPosition(cfpos, status)) {
        int32_t field = cfpos.getField();

        bool isElement = field == ULISTFMT_ELEMENT_FIELD;  

        uint32_t start = uint32_t(cfpos.getStart());
        uint32_t end = uint32_t(cfpos.getLimit());

        // A literal part before the current one, if any.
        if (start > lastEnd && !addPart(lastEnd, start, &JSAtomState::literal)) {
            return false;
        }

        if (!addPart(start, end, isElement ? &JSAtomState::element
                                          : &JSAtomState::literal))
        {
            return false;
        }

        lastEnd = end;
    }

    if (U_FAILURE(status)) {
        intl::ReportInternalError(cx);
        return false;
    }

    // Trailing literal, if any.
    if (uint32_t(overallResult->length()) > lastEnd &&
        !addPart(lastEnd, uint32_t(overallResult->length()), &JSAtomState::literal))
    {
        return false;
    }

    args.rval().setObject(*partsArray);
    return true;
}