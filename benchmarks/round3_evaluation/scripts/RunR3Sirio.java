import java.io.File;
import java.util.*;
import javax.xml.parsers.*;
import org.w3c.dom.*;
import org.oristool.analyzer.Succession;
import org.oristool.analyzer.graph.SuccessionGraph;
import org.oristool.analyzer.policy.FIFOPolicy;
import org.oristool.analyzer.stop.IterationsNumberStopCriterion;
import org.oristool.math.OmegaBigDecimal;
import org.oristool.math.domain.DBMZone;
import org.oristool.math.expression.Variable;
import org.oristool.models.pn.Priority;
import org.oristool.models.tpn.TimedAnalysis;
import org.oristool.models.tpn.TimedStateFeature;
import org.oristool.models.tpn.TimedTransitionFeature;
import org.oristool.petrinet.*;

public class RunR3Sirio {
  private static class ParsedNet {
    PetriNet net = new PetriNet();
    Marking init = new Marking();
  }

  private static ParsedNet loadXpn(String path) throws Exception {
    ParsedNet res = new ParsedNet();
    DocumentBuilderFactory dbf = DocumentBuilderFactory.newInstance();
    DocumentBuilder db = dbf.newDocumentBuilder();
    Document doc = db.parse(new File(path));
    doc.getDocumentElement().normalize();

    Map<String, Place> places = new LinkedHashMap<>();
    Map<String, Transition> trans = new LinkedHashMap<>();

    NodeList placeNodes = doc.getElementsByTagName("place");
    for (int i = 0; i < placeNodes.getLength(); i++) {
      Element el = (Element) placeNodes.item(i);
      String name = el.getAttribute("name");
      int marking = Integer.parseInt(el.getAttribute("marking"));
      Place p = res.net.addPlace(name);
      places.put(name, p);
      if (marking > 0) {
        res.init.setTokens(p, marking);
      }
    }

    NodeList transNodes = doc.getElementsByTagName("transition");
    for (int i = 0; i < transNodes.getLength(); i++) {
      Element el = (Element) transNodes.item(i);
      String name = el.getAttribute("name");
      String eft = el.getAttribute("eft");
      String lft = el.getAttribute("lft");
      Transition t = res.net.addTransition(name);
      t.addFeature(new TimedTransitionFeature(eft, lft));
      if (el.hasAttribute("priority") && !el.getAttribute("priority").isEmpty()) {
        int prio = Integer.parseInt(el.getAttribute("priority"));
        t.addFeature(new Priority(prio));
      }
      trans.put(name, t);
    }

    NodeList preNodes = doc.getElementsByTagName("pre");
    for (int i = 0; i < preNodes.getLength(); i++) {
      Element el = (Element) preNodes.item(i);
      Place p = places.get(el.getAttribute("place"));
      Transition t = trans.get(el.getAttribute("transition"));
      int w = el.hasAttribute("weight") && !el.getAttribute("weight").isEmpty()
          ? Integer.parseInt(el.getAttribute("weight")) : 1;
      res.net.addPrecondition(p, t, w);
    }

    NodeList postNodes = doc.getElementsByTagName("post");
    for (int i = 0; i < postNodes.getLength(); i++) {
      Element el = (Element) postNodes.item(i);
      Transition t = trans.get(el.getAttribute("transition"));
      Place p = places.get(el.getAttribute("place"));
      int w = el.hasAttribute("weight") && !el.getAttribute("weight").isEmpty()
          ? Integer.parseInt(el.getAttribute("weight")) : 1;
      res.net.addPostcondition(t, p, w);
    }

    NodeList inhNodes = doc.getElementsByTagName("inhibitor");
    for (int i = 0; i < inhNodes.getLength(); i++) {
      Element el = (Element) inhNodes.item(i);
      Place p = places.get(el.getAttribute("place"));
      Transition t = trans.get(el.getAttribute("transition"));
      int w = el.hasAttribute("weight") && !el.getAttribute("weight").isEmpty()
          ? Integer.parseInt(el.getAttribute("weight")) : 1;
      res.net.addInhibitorArc(p, t, w);
    }

    return res;
  }

  public static void main(String[] args) throws Exception {
    if (args.length < 1) {
      System.err.println("Usage: RunR3Sirio <file.xpn> [--target <trans>] [--finite-iter N] [--age-iter N]");
      System.exit(2);
    }
    String xpnPath = args[0];
    String targetTrans = null;
    int finiteIter = 2000;
    int ageIter = 200;
    for (int i = 1; i < args.length; i++) {
      if ("--target".equals(args[i]) && i + 1 < args.length) {
        targetTrans = args[++i];
      } else if ("--finite-iter".equals(args[i]) && i + 1 < args.length) {
        finiteIter = Integer.parseInt(args[++i]);
      } else if ("--age-iter".equals(args[i]) && i + 1 < args.length) {
        ageIter = Integer.parseInt(args[++i]);
      }
    }

    final int fIter = finiteIter;
    final int aIter = ageIter;

    ParsedNet pnFinite = loadXpn(xpnPath);
    long t0 = System.nanoTime();
    TimedAnalysis finiteAnalysis = TimedAnalysis.builder()
        .includeAge(false)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(fIter))
        .build();
    SuccessionGraph sgFinite = finiteAnalysis.compute(pnFinite.net, pnFinite.init);
    double finiteMs = (System.nanoTime() - t0) / 1_000_000.0;

    ParsedNet pnAge = loadXpn(xpnPath);
    long t1 = System.nanoTime();
    TimedAnalysis ageAnalysis = TimedAnalysis.builder()
        .includeAge(true)
        .markRegenerations(false)
        .excludeZeroProb(false)
        .policy(FIFOPolicy::new)
        .stopOn(() -> new IterationsNumberStopCriterion(aIter))
        .build();
    SuccessionGraph sgAge = ageAnalysis.compute(pnAge.net, pnAge.init);
    double ageMs = (System.nanoTime() - t1) / 1_000_000.0;

    Double minTime = null;
    Double maxTime = null;
    Double firstMin = null;
    Double firstMax = null;
    boolean unbounded = false;
    int targetCount = 0;

    if (targetTrans != null) {
      for (Succession s : sgAge.getSuccessions()) {
        if (targetTrans.equals(s.getEvent().getName())) {
          targetCount++;
          TimedStateFeature tsf = s.getChild().getFeature(TimedStateFeature.class);
          if (tsf != null) {
            DBMZone zone = tsf.getDomain();
            OmegaBigDecimal ubNeg = zone.getBound(Variable.AGE, Variable.TSTAR);
            OmegaBigDecimal lbNeg = zone.getBound(Variable.TSTAR, Variable.AGE);
            double lo = -ubNeg.doubleValue();
            if (firstMin == null || lo < firstMin) {
              if (targetCount == 1) {
                firstMin = lo;
              }
            }
            if (!lbNeg.isFinite()) {
              unbounded = true;
            } else {
              double hi = lbNeg.doubleValue();
              if (targetCount == 1) {
                firstMax = hi;
              }
              maxTime = (maxTime == null) ? hi : Math.max(maxTime, hi);
            }
            minTime = (minTime == null) ? lo : Math.min(minTime, lo);
          }
        }
      }
    }

    StringBuilder sb = new StringBuilder();
    sb.append("{\n");
    sb.append("  \"xpn\": \"").append(xpnPath.replace("\\", "\\\\")).append("\",\n");
    sb.append("  \"finite_states\": ").append(sgFinite.getNodes().size()).append(",\n");
    sb.append("  \"finite_edges\": ").append(sgFinite.getSuccessions().size()).append(",\n");
    sb.append("  \"finite_engine_ms\": ").append(String.format(Locale.US, "%.4f", finiteMs)).append(",\n");
    sb.append("  \"age_states\": ").append(sgAge.getNodes().size()).append(",\n");
    sb.append("  \"age_edges\": ").append(sgAge.getSuccessions().size()).append(",\n");
    sb.append("  \"age_engine_ms\": ").append(String.format(Locale.US, "%.4f", ageMs)).append(",\n");
    sb.append("  \"target\": ").append(targetTrans == null ? "null" : ("\"" + targetTrans + "\"")).append(",\n");
    sb.append("  \"target_firings\": ").append(targetCount).append(",\n");
    sb.append("  \"first_firing_min\": ").append(firstMin == null ? "null" : String.format(Locale.US, "%.6g", firstMin)).append(",\n");
    sb.append("  \"first_firing_max\": ").append(firstMax == null ? "null" : String.format(Locale.US, "%.6g", firstMax)).append(",\n");
    sb.append("  \"resp_min\": ").append(minTime == null ? "null" : String.format(Locale.US, "%.6g", minTime)).append(",\n");
    sb.append("  \"resp_max\": ").append(unbounded ? "\"inf\"" : (maxTime == null ? "null" : String.format(Locale.US, "%.6g", maxTime))).append("\n");
    sb.append("}\n");
    System.out.print(sb.toString());
  }
}
