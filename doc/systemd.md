### Integration with systemd

It is likely that you are a systemd user, and you want newm to integrate with with it. To do this you must add the following to your configuration file in the on_startup function:

```python
def on_startup():
    os.system("systemctl --user import-environment DISPLAY WAYLAND_DISPLAY XDG_CURRENT_DESKTOP")
    os.system("hash dbus-update-activation-environment 2>/dev/null && \
        dbus-update-activation-environment --systemd DISPLAY \
        WAYLAND_DISPLAY XDG_CURRENT_DESKTOP")
```

With this, systemd and newm are seamlessly integrated.

This is also what the portals need to share the screen: install `xdg-desktop-portal-wlr` and `xdg-desktop-portal-gtk`.

Before the computer is suspended or hibernates newm locks the screen on its own, unless `lock_on_wakeup` is off.
