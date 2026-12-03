/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_ShadowStyleManager_h
#define mozilla_ShadowStyleManager_h

#include "nsHashKeys.h"
#include "nsISupportsImpl.h"
#include "nsIStyleRuleProcessor.h"
#include "nsTArray.h"
#include "nsTHashtable.h"

class nsPresContext;
class nsRuleWalker;
struct ElementDependentRuleProcessorData;

namespace mozilla {

class StyleSheet;
struct OriginRuleState;

namespace dom {
class ShadowRoot;
} // namespace dom

/**
 * Manages CSS rule processors and style rule walking for ShadowRoot trees
 * belonging to a document.
 */
class ShadowStyleManager final
{
public:
  NS_INLINE_DECL_REFCOUNTING(ShadowStyleManager)

  ShadowStyleManager() {}

  void AddShadowRoot(dom::ShadowRoot* aShadowRoot);
  void RemoveShadowRoot(dom::ShadowRoot* aShadowRoot);

  void WalkRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                 ElementDependentRuleProcessorData* aData,
                 bool* aCutOffInheritance,
                 nsRuleWalker* aRuleWalker = nullptr,
                 OriginRuleState* aState = nullptr);

  void WalkAllRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                    ElementDependentRuleProcessorData* aData);

  void WalkAllHostRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                        ElementDependentRuleProcessorData* aData);

  nsresult MediumFeaturesChanged(nsPresContext* aPresContext,
                                 bool* aRulesChanged);

  void AppendAllSheets(nsTArray<StyleSheet*>& aArray);

private:
  ~ShadowStyleManager() {}

  nsTHashtable<nsPtrHashKey<dom::ShadowRoot>> mShadowRoots;
};

} // namespace mozilla

#endif // mozilla_ShadowStyleManager_h
