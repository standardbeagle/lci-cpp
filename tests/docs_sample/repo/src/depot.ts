export interface Parcel {
  id: string;
  route: string;
}

/** Keeps the parcels of each route until the van comes. */
export class Depot {
  private shelves = new Map<string, Parcel[]>();

  /** The place where the parcels of a route wait. */
  shelfFor(route: string): Parcel[] {
    const shelf = this.shelves.get(route) ?? [];
    this.shelves.set(route, shelf);
    return shelf;
  }

  store(parcel: Parcel): void {
    this.shelfFor(parcel.route).push(parcel);
  }
}
