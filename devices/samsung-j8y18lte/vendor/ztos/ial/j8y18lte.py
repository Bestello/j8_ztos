"""ztOSIAL vendor overrides for Samsung Galaxy J8 (SM-J810G, j8y18lte)."""

from ztos_ial.backends import generic, read


class Power(generic.Power):
    """sm5708-battery does not expose POWER_SUPPLY_PROP_STATUS; sm5708-charger does."""

    def props(self):
        out = super().props()
        status_node = self.node('status', self.charger) if self.charger else ''
        if status_node:
            out['Status'] = (read(status_node, 'Unknown') or 'Unknown').lower().replace(' ', '-')
            out['StatusNode'] = status_node
        return out
