/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "mozilla/ShadowStyleManager.h"

#include "mozilla/dom/Element.h"
#include "mozilla/dom/ShadowRoot.h"
#include "nsCSSRuleProcessor.h"
#include "nsIContent.h"
#include "nsRuleProcessorData.h"
#include "nsStyleSet.h"

namespace mozilla {

using dom::ShadowRoot;

void
ShadowStyleManager::AddShadowRoot(ShadowRoot* aShadowRoot)
{
  MOZ_ASSERT(aShadowRoot);
  mShadowRoots.PutEntry(aShadowRoot);
}

void
ShadowStyleManager::RemoveShadowRoot(ShadowRoot* aShadowRoot)
{
  MOZ_ASSERT(aShadowRoot);
  mShadowRoots.RemoveEntry(aShadowRoot);
}

static void
WalkRuleProcessors(nsIStyleRuleProcessor* aRuleProc,
                   nsIStyleRuleProcessor::EnumFunc aFunc,
                   ElementDependentRuleProcessorData* aData,
                   nsRuleWalker* aRuleWalker = nullptr,
                   OriginRuleState* aState = nullptr)
{
  if (aRuleWalker && aState) {
    aState->FileRules(aRuleProc, aFunc, aData, aRuleWalker, SheetType::Doc,
                      false);
    return;
  }
  nsTArray<nsCOMPtr<nsIStyleRuleProcessor>>* children =
    aRuleProc->GetChildRuleProcessors();
  if (children) {
    for (uint32_t i = 0; i < children->Length(); ++i) {
      (*aFunc)((*children)[i], aData);
    }
    return;
  }
  (*aFunc)(aRuleProc, aData);
}

void
ShadowStyleManager::WalkRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                              ElementDependentRuleProcessorData* aData,
                              bool* aCutOffInheritance,
                              nsRuleWalker* aRuleWalker,
                              OriginRuleState* aState)
{
  *aCutOffInheritance = false;

  NS_ASSERTION(aData->mElement, "How did that happen?");

  // 1. Walk the rules in the element's own shadow root for :host / :host().
  aData->mTreeMatchContext.mOnlyMatchHostPseudo = true;
  aData->mElementIsFeatureless = true;

  if (ShadowRoot* currentShadow = aData->mElement->GetShadowRoot()) {
    if (nsCSSRuleProcessor* ruleProc = currentShadow->EnsureRuleProcessor()) {
      aData->mTreeMatchContext.mScopedRoot = aData->mElement;
      WalkRuleProcessors(ruleProc, aFunc, aData, aRuleWalker, aState);
    }
  }

  aData->mElementIsFeatureless = false;
  aData->mTreeMatchContext.mOnlyMatchHostPseudo = false;

  // 2. Walk enclosing shadow roots for ::slotted() rules if assigned to a slot.
  if (aData->mElement->GetAssignedSlot()) {
    aData->mTreeMatchContext.mRestrictToSlottedPseudo = true;

    AutoTArray<ShadowRoot*, 2> stack;
    bool foundTopmostScope = false;
    for (nsIContent* parent = aData->mElement->GetFlattenedTreeParent();
         parent;
         parent = parent->GetFlattenedTreeParent()) {
      ShadowRoot* currentShadow = parent->GetShadowRoot();
      if (!currentShadow || !currentShadow->EnsureRuleProcessor()) {
        continue;
      }
      stack.AppendElement(currentShadow);

      if (!foundTopmostScope) {
        aData->mTreeMatchContext.mScopedRoot = parent;
        foundTopmostScope = true;
      }
    }

    while (!stack.IsEmpty()) {
      uint32_t index = stack.Length() - 1;
      ShadowRoot* shadow = stack.ElementAt(index);
      stack.RemoveElementAt(index);

      if (nsCSSRuleProcessor* ruleProc = shadow->EnsureRuleProcessor()) {
        aData->mTreeMatchContext.mForAssignedSlot = true;
        aData->mTreeMatchContext.mIsTopmostScope = (index == 0);
        WalkRuleProcessors(ruleProc, aFunc, aData, aRuleWalker, aState);
      }
    }

    aData->mTreeMatchContext.mForAssignedSlot = false;
    aData->mTreeMatchContext.mIsTopmostScope = false;
    aData->mTreeMatchContext.mRestrictToSlottedPseudo = false;
  }

  // 3. Walk the containing shadow root for elements inside a shadow tree.
  // Shadow DOM cuts off outer document style rules (encapsulation boundary).
  if (ShadowRoot* containingShadow = aData->mElement->GetContainingShadow()) {
    if (nsCSSRuleProcessor* ruleProc = containingShadow->EnsureRuleProcessor()) {
      aData->mTreeMatchContext.mScopedRoot = containingShadow->GetHost();
      WalkRuleProcessors(ruleProc, aFunc, aData, aRuleWalker, aState);
    }
    *aCutOffInheritance = true;
  }

  aData->mTreeMatchContext.mScopedRoot = nullptr;
}

void
ShadowStyleManager::WalkAllRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                                 ElementDependentRuleProcessorData* aData)
{
  for (auto iter = mShadowRoots.Iter(); !iter.Done(); iter.Next()) {
    ShadowRoot* shadowRoot = iter.Get()->GetKey();
    if (nsCSSRuleProcessor* ruleProc = shadowRoot->EnsureRuleProcessor()) {
      WalkRuleProcessors(ruleProc, aFunc, aData);
    }
  }
}

void
ShadowStyleManager::WalkAllHostRules(nsIStyleRuleProcessor::EnumFunc aFunc,
                                     ElementDependentRuleProcessorData* aData)
{
  bool oldOnlyMatchHostPseudo = aData->mTreeMatchContext.mOnlyMatchHostPseudo;
  nsIContent* oldScopedRoot = aData->mTreeMatchContext.mScopedRoot;
  aData->mTreeMatchContext.mOnlyMatchHostPseudo = true;

  for (auto iter = mShadowRoots.Iter(); !iter.Done(); iter.Next()) {
    ShadowRoot* shadowRoot = iter.Get()->GetKey();
    if (nsCSSRuleProcessor* ruleProc = shadowRoot->EnsureRuleProcessor()) {
      aData->mTreeMatchContext.mScopedRoot = shadowRoot->GetHost();
      WalkRuleProcessors(ruleProc, aFunc, aData);
    }
  }

  aData->mTreeMatchContext.mScopedRoot = oldScopedRoot;
  aData->mTreeMatchContext.mOnlyMatchHostPseudo = oldOnlyMatchHostPseudo;
}

nsresult
ShadowStyleManager::MediumFeaturesChanged(nsPresContext* aPresContext,
                                          bool* aRulesChanged)
{
  *aRulesChanged = false;
  for (auto iter = mShadowRoots.Iter(); !iter.Done(); iter.Next()) {
    ShadowRoot* shadowRoot = iter.Get()->GetKey();
    if (nsCSSRuleProcessor* ruleProc = shadowRoot->EnsureRuleProcessor()) {
      if (ruleProc->MediumFeaturesChanged(aPresContext)) {
        *aRulesChanged = true;
      }
    }
  }
  return NS_OK;
}

void
ShadowStyleManager::AppendAllSheets(nsTArray<StyleSheet*>& aArray)
{
  for (auto iter = mShadowRoots.Iter(); !iter.Done(); iter.Next()) {
    ShadowRoot* shadowRoot = iter.Get()->GetKey();
    shadowRoot->AppendAllSheets(aArray);
  }
}

} // namespace mozilla
