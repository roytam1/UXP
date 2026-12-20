/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * One `<feature>: <value>` test, as written inside a condition's parentheses.
 *
 * Shared by @media and @container, so the struct lives on its own header and
 * neither the condition tree nor the media list depends on the other.
 */

#ifndef nsMediaExpression_h_
#define nsMediaExpression_h_

#include "nsCSSValue.h"

class nsPresContext;
struct nsMediaFeature;

struct nsMediaExpression {
  enum Range { eMin, eMax, eEqual, eMinExclusive, eMaxExclusive };

  const nsMediaFeature *mFeature;
  Range mRange;
  nsCSSValue mValue;

  // aActualValue must be obtained from mFeature->mGetter
  bool Matches(nsPresContext* aPresContext,
               const nsCSSValue& aActualValue) const;

  bool operator==(const nsMediaExpression& aOther) const {
    return mFeature == aOther.mFeature && // pointer equality fine (atom-like)
           mRange == aOther.mRange &&
           mValue == aOther.mValue;
  }
  bool operator!=(const nsMediaExpression& aOther) const {
    return !(*this == aOther);
  }
};

/**
 * Append aExpression to aString in canonical form, without the parentheses
 * that enclose a condition term.  Shared between @media serialisation, where
 * the caller writes the parentheses, and condition tree serialisation.
 */
void AppendMediaExpressionToString(nsAString& aString,
                                   const nsMediaExpression& aExpression);

#endif /* nsMediaExpression_h_ */