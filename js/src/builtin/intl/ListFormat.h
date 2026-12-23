/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef builtin_intl_ListFormat_h
#define builtin_intl_ListFormat_h

#include "mozilla/Attributes.h"

#include <stdint.h>

#include "builtin/SelfHostingDefines.h"
#include "js/Class.h"
#include "vm/NativeObject.h"
#include "unicode/utypes.h"

// |icu| is a namespace alias (see unicode/uversion.h), so the forward
// declaration has to go through U_NAMESPACE_BEGIN, not `namespace icu`.
U_NAMESPACE_BEGIN
class ListFormatter;
U_NAMESPACE_END

namespace js {

class FreeOp;

class ListFormatObject : public NativeObject
{
  public:
    static const Class class_;

    static constexpr uint32_t INTERNALS_SLOT = 0;
    static constexpr uint32_t ULIST_FORMAT_SLOT = 1;
    static constexpr uint32_t SLOT_COUNT = 2;

    static_assert(INTERNALS_SLOT == INTL_INTERNALS_OBJECT_SLOT,
                  "INTERNALS_SLOT must match self-hosting define for internals object slot");

    icu::ListFormatter* getListFormatter() const {
        const Value& slot = getReservedSlot(ULIST_FORMAT_SLOT);
        if (slot.isUndefined()) {
            return nullptr;
        }
        return static_cast<icu::ListFormatter*>(slot.toPrivate());
    }

    void setListFormatter(icu::ListFormatter* listFormatter) {
        setReservedSlot(ULIST_FORMAT_SLOT, PrivateValue(listFormatter));
    }

  private:
    static const ClassOps classOps_;

    static void finalize(FreeOp* fop, JSObject* obj);
};

extern JSObject*
CreateListFormatPrototype(JSContext* cx, JS::Handle<JSObject*> Intl,
                          JS::Handle<GlobalObject*> global);

/**
 * Returns a list as a string formatted according to the effective locale and
 * the formatting options of the given ListFormat.
 *
 * list should be an array-like object whose elements are converted to strings.
 * formatToParts selects between the string result and the parts array.
 *
 * Usage: formatted = intl_FormatList(listFormat, list, formatToParts)
 */
[[nodiscard]] extern bool intl_FormatList(JSContext* cx, unsigned argc, Value* vp);

} // namespace js

#endif /* builtin_intl_ListFormat_h */