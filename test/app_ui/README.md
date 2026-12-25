# app_ui: the App UI without a board

`mock.ps1` serves `components/ui_http_server/html/app.html` and answers its requests with sample
data, to work on the page or try it out (PowerShell 7):

```
pwsh -NoProfile -File test/app_ui/mock.ps1      # then open http://localhost:8099/
```

Login, password and firmware upload are imitated; settings are accepted but not kept.

`images.ps1` makes the pictures in `doc/img` from `scene.html`, which shows the real page in its
screens (Windows with Microsoft Edge). Run it again after a change of the page.
