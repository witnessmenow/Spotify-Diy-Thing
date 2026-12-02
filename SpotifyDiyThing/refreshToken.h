#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <esp_system.h>

/*
 * Spotify only permits plain HTTP redirect URIs for loopback addresses, so the
 * authorization flow uses a loopback URI on the computer/phone running the
 * browser. The redirect cannot point at the ESP32 itself because 127.0.0.1 is
 * always the machine running the browser.
 *
 * After Spotify redirects to 127.0.0.1 the browser will show a connection
 * error. That is expected: copy the full URL from the address bar and paste it
 * into the device's web page, or run tools/local_callback.py to forward the
 * code automatically.
 *
 * If you use a different loopback port, override this value, e.g.:
 *   build_flags = -DSPOTIFY_REDIRECT_URI=\"http://127.0.0.1:12345/callback\"
 */
#ifndef SPOTIFY_REDIRECT_URI
#define SPOTIFY_REDIRECT_URI "http://127.0.0.1:53682/callback"
#endif

SpotifyArduino *spotify_refresh;

bool haveRefreshToken = false;
char refreshToken[400];

char *clientIdRefresh;

WebServer server(80);

String urlEncode(const char *value)
{
  String encoded;
  const char *hex = "0123456789ABCDEF";

  while (*value)
  {
    unsigned char c = (unsigned char)*value++;
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
    {
      encoded += (char)c;
    }
    else
    {
      encoded += '%';
      encoded += hex[(c >> 4) & 0x0F];
      encoded += hex[c & 0x0F];
    }
  }

  return encoded;
}

String urlDecode(const String &value)
{
  String decoded;

  for (size_t i = 0; i < value.length(); i++)
  {
    char c = value[i];
    if (c == '+')
    {
      decoded += ' ';
    }
    else if (c == '%' && i + 2 < value.length())
    {
      char hex[3] = {value[i + 1], value[i + 2], '\0'};
      decoded += (char)strtol(hex, NULL, 16);
      i += 2;
    }
    else
    {
      decoded += c;
    }
  }

  return decoded;
}

// Per-authorization random value. Spotify echoes it back in "state", which lets
// the device reject authorization codes that it did not ask for.
String oauthStateNonce;

String generateStateNonce()
{
  char nonce[9];
  snprintf(nonce, sizeof(nonce), "%08x", (unsigned int)esp_random());
  return String(nonce);
}

String buildState()
{
  String state = oauthStateNonce;
  state += "_";
  state += WiFi.localIP().toString();
  return state;
}

bool stateMatches(const String &state)
{
  return oauthStateNonce.length() > 0 && state == buildState();
}

int findParam(const String &input, const char *name)
{
  String key = String(name) + "=";
  int from = 0;

  while (true)
  {
    int index = input.indexOf(key, from);
    if (index < 0)
    {
      return -1;
    }
    if (index == 0 || input[index - 1] == '?' || input[index - 1] == '&')
    {
      return index;
    }
    from = index + 1;
  }
}

String extractQueryParam(const String &input, const char *name)
{
  int index = findParam(input, name);
  if (index < 0)
  {
    return "";
  }

  int start = index + strlen(name) + 1;
  int end = input.indexOf('&', start);
  if (end < 0)
  {
    end = input.length();
  }

  return urlDecode(input.substring(start, end));
}

String buildAuthorizeUrl()
{
  String state = buildState();
  String url = "https://accounts.spotify.com/authorize?client_id=";
  url += urlEncode(clientIdRefresh);
  url += "&response_type=code&redirect_uri=";
  url += urlEncode(SPOTIFY_REDIRECT_URI);
  url += "&scope=";
  url += urlEncode("user-read-playback-state user-modify-playback-state");
  url += "&state=";
  url += urlEncode(state.c_str());
  return url;
}

bool exchangeCodeForRefreshToken(const String &code)
{
  // The SpotifyArduino library puts the redirect URL straight into the POST
  // body, so it needs to be URL encoded.
  String encodedRedirectURI = urlEncode(SPOTIFY_REDIRECT_URI);
  const char *rt = spotify_refresh->requestAccessTokens(code.c_str(), encodedRedirectURI.c_str());

  if (rt == NULL || rt[0] == '\0')
  {
    return false;
  }

  strncpy(refreshToken, rt, sizeof(refreshToken) - 1);
  refreshToken[sizeof(refreshToken) - 1] = '\0';
  haveRefreshToken = true;
  return true;
}

void sendAuthResult(bool success, const char *failureMessage)
{
  if (success)
  {
    server.send(200, "text/html",
                "<html><body><h2>Device authorized!</h2>"
                "<p>You can close this page. Your Spotify DIY Thing is ready.</p>"
                "</body></html>");
  }
  else
  {
    String message = "<html><body><h2>Authorization failed.</h2><p>";
    message += failureMessage;
    message += "</p><p><a href=\"/\">Go back and try again</a></p></body></html>";
    server.send(500, "text/html", message);
  }
}

void handleRoot()
{
  oauthStateNonce = generateStateNonce();
  String authorizeUrl = buildAuthorizeUrl();

  const char *webpageTemplate =
    R"(
<!DOCTYPE html>
<html>
  <head>
    <meta charset="utf-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no" />
    <title>Spotify DIY Thing</title>
  </head>
  <body>
    <h2>Spotify DIY Thing</h2>
    <p><a href="%s">Authorize this device with Spotify</a></p>
    <p>Add this exact redirect URI to your Spotify app's "Redirect URIs":</p>
    <p><code>%s</code></p>
    <p><strong>After you approve the app, your browser will try to open the
    redirect URI and show a connection error. That is expected.</strong>
    Copy the <em>full URL</em> from the browser's address bar and paste it
    below. The URL must include the <code>state</code> parameter; a bare
    authorization code is not accepted.</p>
    <form action="/manual" method="get">
      <input type="text" name="code" placeholder="Paste the full callback URL" style="width:32em">
      <button type="submit">Submit</button>
    </form>
    <p>If you are running <code>tools/local_callback.py</code> on this computer,
    the code is sent to the device automatically and you do not need to paste it.</p>
  </body>
</html>
)";

  char webpage[2048];
  snprintf(webpage, sizeof(webpage), webpageTemplate, authorizeUrl.c_str(), SPOTIFY_REDIRECT_URI);
  server.send(200, "text/html", webpage);
}

void handleCallback()
{
  if (server.hasArg("error"))
  {
    String message = "Spotify authorization failed: ";
    message += server.arg("error");
    server.send(400, "text/plain", message);
    return;
  }

  if (!server.hasArg("code") || server.arg("code").length() == 0)
  {
    server.send(400, "text/plain", "Missing authorization code. Open the device page and try again.");
    return;
  }

  if (!server.hasArg("state") || !stateMatches(server.arg("state")))
  {
    server.send(403, "text/plain",
                "Invalid or missing state. Open the device page and start the authorization again.");
    return;
  }

  sendAuthResult(exchangeCodeForRefreshToken(server.arg("code")),
                 "The device could not get a refresh token. Check the serial monitor and try again.");
}

void handleManual()
{
  if (!server.hasArg("code") || server.arg("code").length() == 0)
  {
    server.send(400, "text/html",
                "<html><body><h2>No code provided.</h2><p><a href=\"/\">Go back</a></p></body></html>");
    return;
  }

  String input = server.arg("code");
  input.trim();

  if (findParam(input, "code") < 0)
  {
    server.send(400, "text/html",
                "<html><body><h2>Paste the full callback URL.</h2>"
                "<p>A bare authorization code cannot be verified. Copy the whole "
                "URL from the browser's address bar, including the "
                "<code>state</code> parameter, and paste it here.</p>"
                "<p><a href=\"/\">Go back</a></p></body></html>");
    return;
  }

  String code = extractQueryParam(input, "code");
  String state = extractQueryParam(input, "state");

  if (code.length() == 0)
  {
    server.send(400, "text/html",
                "<html><body><h2>Could not find an authorization code in that value.</h2><p><a href=\"/\">Go back</a></p></body></html>");
    return;
  }

  if (!stateMatches(state))
  {
    server.send(403, "text/html",
                "<html><body><h2>Invalid or expired state.</h2>"
                "<p>Open the device page and start the authorization again; the "
                "callback URL must come from the same session.</p>"
                "<p><a href=\"/\">Go back</a></p></body></html>");
    return;
  }

  sendAuthResult(exchangeCodeForRefreshToken(code),
                 "The device could not get a refresh token. Check the serial monitor and try again.");
}

void handleNotFound()
{
  String message = "File Not Found\n\n";
  message += "URI: ";
  message += server.uri();
  message += "\nMethod: ";
  message += (server.method() == HTTP_GET) ? "GET" : "POST";
  message += "\nArguments: ";
  message += server.args();
  message += "\n";

  for (uint8_t i = 0; i < server.args(); i++)
  {
    message += " " + server.argName(i) + ": " + server.arg(i) + "\n";
  }

  Serial.print(message);
  server.send(404, "text/plain", message);
}

bool launchRefreshTokenFlow(SpotifyArduino *spotifyObj, char *clientId)
{
  spotify_refresh = spotifyObj;
  clientIdRefresh = clientId;

  server.on("/", handleRoot);
  server.on("/callback/", handleCallback);
  server.on("/manual", handleManual);
  server.onNotFound(handleNotFound);
  server.begin();

  delay(100);

  while (!haveRefreshToken)
  {
    server.handleClient();
    delay(1);
  }

  return true;
}
