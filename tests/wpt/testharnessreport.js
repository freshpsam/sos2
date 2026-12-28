// testharness.js's hook for SOS2's runs of web-platform-tests (tests/wpt/run.py,
// docs/wpt.md), served in place of WPT's own: results are not drawn, timeouts
// are stretched by MULTIPLIER for an emulated machine, and once the test is
// done its results go to the run's server, at PLAIN_ORIGIN or over TLS at
// SECURE_ORIGIN as the test's page is, and the page moves on to back.py for
// the next test. A test whose policy blocks the post (connect-src) sends
// them with that move, as a form. A frame that loads testharness.js reports
// to its parent as usual, and a window a test opened reports to no one: a
// popup over its opener, or a page of its own whose history holds just it. A
// navigate listener a test left behind (navigation-api's) could cancel or
// intercept the move, so the hook's own listener goes first and keeps the
// event from it.
(function() {
  var server = (location.protocol == "https:" ? "SECURE_ORIGIN" : "PLAIN_ORIGIN") + "/sos2/";
  add_completion_callback(function(tests, harness) {
    if (window !== window.top || window.opener || history.length < 2) return;
    var report = JSON.stringify({
      status: harness.status,
      message: harness.message || null,
      subtests: tests.map(function(test) {
        return {name: test.name, status: test.status, message: test.message || null};
      })
    });
    var leave = function() {
      if (self.navigation)
        navigation.addEventListener("navigate",
                                    function(e) { e.stopImmediatePropagation(); }, true);
    };
    var back = function() {
      leave();
      location.href = server + "back.py";
    };
    var withBack = function() {
      var form = document.createElement("form");
      form.method = "POST";
      form.action = server + "back.py";
      form.acceptCharset = "utf-8"; // not the test page's encoding
      var field = document.createElement("textarea");
      field.name = "results";
      field.value = report;
      form.appendChild(field);
      (document.body || document.documentElement).appendChild(form);
      leave();
      form.submit();
    };
    try {
      var request = new XMLHttpRequest();
      request.open("POST", server + "result.py");
      request.onload = back;
      request.onerror = withBack;
      request.send(report);
    } catch (e) {
      withBack();
    }
  });
  setup({output: false, timeout_multiplier: MULTIPLIER});
})();
