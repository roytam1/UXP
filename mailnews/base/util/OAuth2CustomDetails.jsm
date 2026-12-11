/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

var EXPORTED_SYMBOLS = ["OAuth2CustomDetails"];

var { classes: Cc, interfaces: Ci, utils: Cu } = Components;

Cu.import("resource://gre/modules/Services.jsm");

function OAuth2CustomDetails(aPrefBranch) {
  this.useCustomDetails = aPrefBranch.getBoolPref(
    "oauth2.useCustomDetails",
    false
  );
  this.issuer = OAuth2CustomDetails.getIssuer(
    aPrefBranch,
    this.useCustomDetails
  );
  this.scopes = aPrefBranch.getCharPref("oauth2.scopes", "");
  this.clientId = aPrefBranch.getCharPref("oauth2.clientId", "");
  this.authorizationEndpoint = aPrefBranch.getCharPref(
    "oauth2.authorizationEndpoint",
    ""
  );
  this.tokenEndpoint = aPrefBranch.getCharPref("oauth2.tokenEndpoint", "");
  this.redirectionEndpoint = aPrefBranch.getCharPref(
    "oauth2.redirectionEndpoint",
    ""
  );
  this.clientSecret = aPrefBranch.getCharPref("oauth2.clientSecret", "");
  this.issuerIdentifier = aPrefBranch.getCharPref(
    "oauth2.issuerIdentifier",
    ""
  );
  this.usePKCE = aPrefBranch.getBoolPref("oauth2.usePKCE", false);
  this.useExternalBrowser = aPrefBranch.getBoolPref(
    "oauth2.useExternalBrowser",
    true
  );
}

OAuth2CustomDetails.getIssuer = function(aPrefBranch, aUseCustomDetails) {
  let issuer = aPrefBranch.getCharPref("oauth2.issuer", "");
  if (aUseCustomDetails && !issuer) {
    let uuidGen = Cc["@mozilla.org/uuid-generator;1"].getService(
      Ci.nsIUUIDGenerator
    );
    issuer = uuidGen.generateUUID().toString().substring(1, 37);
    aPrefBranch.setCharPref("oauth2.issuer", issuer);
  }
  return issuer;
};

OAuth2CustomDetails.fromIncomingServer = function(aServer) {
  let prefBranch = Services.prefs.getBranch(`mail.server.${aServer.key}.`);
  return new OAuth2CustomDetails(prefBranch);
};

OAuth2CustomDetails.fromOutgoingServer = function(aServer) {
  let prefBranch = Services.prefs.getBranch(`mail.smtpserver.${aServer.key}.`);
  return new OAuth2CustomDetails(prefBranch);
};
