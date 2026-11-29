import {
  ArrowsExpand,
  ChevronDown,
  ChevronsCollapseUpRight,
  Display,
  Ellipsis,
  FileText,
  Hand,
  Key,
  Keyboard,
  LocationArrow,
  Lock,
  LockOpen,
  MagnifierMinus,
  PaperPlane,
  Plus,
  ShieldCheck,
  Sliders,
  Terminal,
  Volume,
  VolumeXmark,
  Xmark,
} from "@gravity-ui/icons";
const icons = {
  "arrows-expand": ArrowsExpand,
  "chevron-down": ChevronDown,
  "collapse-fullscreen": ChevronsCollapseUpRight,
  display: Display,
  ellipsis: Ellipsis,
  "file-text": FileText,
  hand: Hand,
  key: Key,
  keyboard: Keyboard,
  "location-arrow": LocationArrow,
  lock: Lock,
  "lock-open": LockOpen,
  "magnifier-minus": MagnifierMinus,
  "paper-plane": PaperPlane,
  plus: Plus,
  "shield-check": ShieldCheck,
  sliders: Sliders,
  terminal: Terminal,
  volume: Volume,
  "volume-off": VolumeXmark,
  xmark: Xmark,
};
export type IconName = keyof typeof icons;
export function Icon({
  name,
  className = "size-5",
}: {
  name: IconName;
  className?: string;
}) {
  const Glyph = icons[name];
  return <Glyph className={className} aria-hidden="true" />;
}
