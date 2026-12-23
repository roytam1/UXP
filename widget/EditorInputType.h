/* -*- Mode: C++; tab-width: 2; indent-tabs-mode: nil; c-basic-offset: 2 -*- */
/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef mozilla_EditorInputType_h
#define mozilla_EditorInputType_h

#include "nsString.h"

namespace mozilla {

/**
 * The value of InputEvent.inputType.  Each item maps 1:1 to a DOM string
 * below, so the order here is not significant, but the items must stay
 * contiguous from zero for GetEditorInputType() to be able to walk them.
 */
enum class EditorInputType : uint8_t
{
  insertText,
  insertLineBreak,
  insertParagraph,
  insertCompositionText,
  deleteContentBackward,
  deleteContentForward,
  deleteWordBackward,
  deleteWordForward,
  deleteSoftLineBackward,
  deleteSoftLineForward,
  deleteByCut,
  deleteByDrag,
  insertFromPaste,
  insertFromDrop,
  insertReplacementText,
  historyUndo,
  historyRedo,
  formatSetBlockTextDirection,

  // Sentinel.  Not a valid inputType.
  _Last
};

inline const char*
ToChar(EditorInputType aInputType)
{
  switch (aInputType) {
    case EditorInputType::insertText:
      return "insertText";
    case EditorInputType::insertLineBreak:
      return "insertLineBreak";
    case EditorInputType::insertParagraph:
      return "insertParagraph";
    case EditorInputType::insertCompositionText:
      return "insertCompositionText";
    case EditorInputType::deleteContentBackward:
      return "deleteContentBackward";
    case EditorInputType::deleteContentForward:
      return "deleteContentForward";
    case EditorInputType::deleteWordBackward:
      return "deleteWordBackward";
    case EditorInputType::deleteWordForward:
      return "deleteWordForward";
    case EditorInputType::deleteSoftLineBackward:
      return "deleteSoftLineBackward";
    case EditorInputType::deleteSoftLineForward:
      return "deleteSoftLineForward";
    case EditorInputType::deleteByCut:
      return "deleteByCut";
    case EditorInputType::deleteByDrag:
      return "deleteByDrag";
    case EditorInputType::insertFromPaste:
      return "insertFromPaste";
    case EditorInputType::insertFromDrop:
      return "insertFromDrop";
    case EditorInputType::insertReplacementText:
      return "insertReplacementText";
    case EditorInputType::historyUndo:
      return "historyUndo";
    case EditorInputType::historyRedo:
      return "historyRedo";
    case EditorInputType::formatSetBlockTextDirection:
      return "formatSetBlockTextDirection";
    case EditorInputType::_Last:
      return nullptr;
  }
  return nullptr;
}

inline bool
GetEditorInputType(const nsAString& aInputType, EditorInputType& aOutInputType)
{
  for (uint8_t i = 0; i < static_cast<uint8_t>(EditorInputType::_Last); ++i) {
    EditorInputType inputType = static_cast<EditorInputType>(i);
    const char* name = ToChar(inputType);
    if (name && aInputType.EqualsASCII(name)) {
      aOutInputType = inputType;
      return true;
    }
  }
  return false;
}

} // namespace mozilla

#endif // mozilla_EditorInputType_h