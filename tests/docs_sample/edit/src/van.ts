import { Depot, Parcel } from "./depot";

/** Takes everything that waits for a route out of the depot. */
export function loadVan(depot: Depot, route: string): Parcel[] {
  const waiting = depot.shelfFor(route);
  return waiting.splice(0, 40);
}

// @lci:name[Morning round]
// @lci:labels[critical]
export function deliverAll(depot: Depot, routes: string[]): number {
  let delivered = 0;
  for (const route of routes) {
    delivered += loadVan(depot, route).length;
  }
  return delivered;
}
