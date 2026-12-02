import org.oristool.analyzer.Succession;
import org.oristool.analyzer.graph.SuccessionGraph;
import org.oristool.analyzer.policy.FIFOPolicy;
import org.oristool.analyzer.stop.IterationsNumberStopCriterion;
import org.oristool.models.pn.PetriStateFeature;
import org.oristool.models.pn.Priority;
import org.oristool.models.tpn.TimedAnalysis;
import org.oristool.models.tpn.TimedStateFeature;
import org.oristool.models.tpn.TimedTransitionFeature;
import org.oristool.petrinet.*;

public class RunHwSirio {
  private static PetriNet buildNet(Marking init) {
    PetriNet net = new PetriNet();
    Place aPer = net.addPlace("A_per");
    Place aReady = net.addPlace("A_ready");
    Place aToBBuf = net.addPlace("A_to_B_buf");
    Place bReady = net.addPlace("B_ready");
    Place fReady = net.addPlace("F_ready");
    Place fDone = net.addPlace("F_done");

    Transition aFire = net.addTransition("A_fire");
    aFire.addFeature(new TimedTransitionFeature("20", "20"));
    net.addPrecondition(aPer, aFire);
    net.addPostcondition(aFire, aPer);
    net.addPostcondition(aFire, aReady);

    Transition aExec = net.addTransition("A_exec");
    aExec.addFeature(new TimedTransitionFeature("4", "6"));
    aExec.addFeature(new Priority(97));
    net.addPrecondition(aReady, aExec);
    net.addPostcondition(aExec, aToBBuf);

    Transition aToB = net.addTransition("A_to_B");
    aToB.addFeature(new TimedTransitionFeature("1", "1"));
    net.addPrecondition(aToBBuf, aToB);
    net.addPostcondition(aToB, bReady);

    Transition bExec = net.addTransition("B_exec");
    bExec.addFeature(new TimedTransitionFeature("2", "3"));
    bExec.addFeature(new Priority(98));
    net.addPrecondition(bReady, bExec);

    Transition fExec = net.addTransition("F_exec");
    fExec.addFeature(new TimedTransitionFeature("2", "10"));
    fExec.addFeature(new Priority(96));
    net.addPrecondition(fReady, fExec);
    net.addPostcondition(fExec, fDone);
    net.addInhibitorArc(aReady, fExec);
    net.addInhibitorArc(bReady, fExec);
    net.addInhibitorArc(bReady, aExec);

    init.setTokens(aPer, 1);
    init.setTokens(aReady, 1);
    init.setTokens(fReady, 1);
    return net;
  }

  public static void main(String[] args) {
    Marking initFinite = new Marking();
    PetriNet netFinite = buildNet(initFinite);
    long t0 = System.nanoTime();
    TimedAnalysis finiteAnalysis = TimedAnalysis.builder()
        .includeAge(false)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(200))
        .build();
    SuccessionGraph sgFinite = finiteAnalysis.compute(netFinite, initFinite);
    long finiteMs = (System.nanoTime() - t0) / 1_000_000L;
    System.out.println("=== Sirio Finite SCG (includeAge=false, iter<=200) ===");
    System.out.println("states=" + sgFinite.getNodes().size()
        + ", transitions=" + sgFinite.getSuccessions().size()
        + ", time_ms=" + finiteMs);
    for (Succession s : sgFinite.getSuccessions()) {
      PetriStateFeature psf = s.getChild().getFeature(PetriStateFeature.class);
      TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
      System.out.println("  edge: " + s.getEvent().getName()
          + " -> marking=" + (psf != null ? psf.getMarking() : "?")
          + " domain=" + (tsf != null ? tsf.getDomain() : "?"));
    }

    Marking initAge = new Marking();
    PetriNet netAge = buildNet(initAge);
    long t1 = System.nanoTime();
    TimedAnalysis ageAnalysis = TimedAnalysis.builder()
        .includeAge(true)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(25))
        .build();
    SuccessionGraph sgAge = ageAnalysis.compute(netAge, initAge);
    long ageMs = (System.nanoTime() - t1) / 1_000_000L;
    System.out.println("=== Sirio Age-Tracked SCG (includeAge=true, iter<=25) ===");
    System.out.println("states=" + sgAge.getNodes().size()
        + ", transitions=" + sgAge.getSuccessions().size()
        + ", time_ms=" + ageMs);
    for (Succession s : sgAge.getSuccessions()) {
      PetriStateFeature psf = s.getChild().getFeature(PetriStateFeature.class);
      TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
      System.out.println("  edge: " + s.getEvent().getName()
          + " -> marking=" + (psf != null ? psf.getMarking() : "?")
          + " domain=" + (tsf != null ? tsf.getDomain() : "?"));
    }
  }
}
