// One icon set: 20 px grid, 1.5 px strokes, square joins to match the blocks of the logo.
const PATHS = {
  overview: 'M3 3h6v6H3zM11 3h6v6h-6zM3 11h6v6H3zM11 11h6v6h-6z',
  devices: 'M3 4h14v9H3zM7 17h6M10 13v4',
  collections: 'M3 5h5l2 2h7v9H3z',
  shares: 'M8 12l4-4M9 6l2-2a3.5 3.5 0 0 1 5 5l-2 2M11 14l-2 2a3.5 3.5 0 0 1-5-5l2-2',
  transfers: 'M6 3v13M3 13l3 3 3-3M14 17V4M11 7l3-3 3 3',
  activity: 'M3 5h2M8 5h9M3 10h2M8 10h9M3 15h2M8 15h6',
  settings: 'M3 6h8M15 6h2M11 4v4M3 14h2M9 14h8M9 12v4',
  copy: 'M7 7h10v10H7zM13 7V3H3v10h4',
  check: 'M4 10.5l4 4 8-9',
  menu: 'M3 6h14M3 10h14M3 14h14',
  close: 'M5 5l10 10M15 5L5 15',
  plus: 'M10 4v12M4 10h12',
  alert: 'M10 3l8 14H2zM10 8v4M10 14.5v.5',
  signout: 'M8 3H3v14h5M8 10h9M14 7l3 3-3 3',
} as const;

export type IconName = keyof typeof PATHS;

export function Icon({ name, size = 20 }: { name: IconName; size?: number }) {
  return (
    <svg width={size} height={size} viewBox="0 0 20 20" fill="none" stroke="currentColor" strokeWidth="1.5" aria-hidden="true" focusable="false" className="icon">
      <path d={PATHS[name]} />
    </svg>
  );
}
